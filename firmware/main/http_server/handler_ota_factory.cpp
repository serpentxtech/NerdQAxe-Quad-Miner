#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"

#include "global_state.h"

#include "guards.h"
#include "http_cors.h"
#include "http_utils.h"
#include "macros.h"
#include "psram_allocator.h"

// Allowlist for "Install from release". This is a security control, not a
// convenience setting: the endpoint takes a URL from the client and flashes
// whatever it finds there, so anything outside these prefixes must be refused.
//
// ONLY the generic package registry is trusted, and the exclusion is the whole
// point. GitLab serves release assets from two places, and the other one looks
// like an equally good prefix but is NOT safe:
//
//     https://gitlab.com/-/project/89926810/uploads/<hash>/<file>
//
// That path serves the project's upload area, and on a public project with
// issues enabled any signed-in user can put a file there by attaching it to an
// issue (POST /projects/:id/uploads). Measured on this project: such a file is
// fetchable anonymously and passes every check below. Trusting that prefix
// would let a stranger's upload be accepted as a firmware source. Publishing to
// the package registry requires at least the Developer role, so every release
// asset goes there -- see RELEASING.md.
//
// Pinned to the numeric project id rather than the namespace path, because a
// project can be renamed or transferred and its id cannot; and pinned to the
// single package name "firmware", so nothing else in the registry qualifies.
// The registry answers without a redirect, so for a well-formed asset URL the
// manual redirect loop below never has to leave gitlab.com.
//
// This has to agree with baseReleasesUrl in axe-os/src/app/services/
// github-update.service.ts. Shipping one half of a repoint is worse than
// shipping neither: the frontend then sends URLs this check refuses, and every
// "Install from release" fails with 400 "Invalid or unsafe URL".
static const char *const ALLOWED_FW_URL_PREFIXES[] = {
    "https://gitlab.com/api/v4/projects/89926810/packages/generic/firmware/",
};

#define FW_START 0x10000
#define FW_LEN_MB 4
#define FW_LEN_BYTES (FW_LEN_MB * 1024 * 1024)

#define WWW_START 0x410000
#define WWW_LEN_MB 3
#define WWW_LEN_BYTES (WWW_LEN_MB * 1024 * 1024)

#define CHUNK_SIZE 2048
#define URL_SIZE 4096 // make this big to avoid truncation

#define CHECK_ALLOC(p)                                                                                                             \
    do {                                                                                                                           \
        if (!(p)) {                                                                                                                \
            ESP_LOGE(TAG, "alloc failed: %s", #p);                                                                                 \
            return ESP_ERR_NO_MEM;                                                                                                 \
        }                                                                                                                          \
    } while (0)

static const char *TAG = "http_ota";

// --- HTTP event: capture Location header when requested (per-client via user_data)
esp_err_t http_evt_capture_location(esp_http_client_event_t *evt)
{
    if (!evt || !evt->user_data)
        return ESP_OK;
    redirect_ctx_t *ctx = (redirect_ctx_t *) evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_HEADER && ctx->capture) {
        const char *k = evt->header_key ? evt->header_key : "";
        const char *v = evt->header_value ? evt->header_value : "";
        if (strcasecmp(k, "Location") == 0) {
            strlcpy(ctx->loc, v, sizeof(ctx->loc)); // full value incl. query if present
            ESP_LOGI(TAG, "Location: %s", ctx->loc);
        }
    }
    return ESP_OK;
}

// Read exactly 'len' bytes or fail (premature EOF == error).
// Returns ESP_OK on success; ESP_ERR_INVALID_SIZE on premature EOF; ESP_FAIL on read error.
esp_err_t FactoryOTAUpdate::http_read_exact(esp_http_client_handle_t &client, uint8_t *dst, int len)
{
    uint8_t *p = (uint8_t *) dst;
    size_t left = len;
    while (left) {
        int got = esp_http_client_read(client, (char *) p, (int) left);
        if (got < 0)
            return ESP_FAIL; // read error
        if (got == 0)
            return ESP_ERR_INVALID_SIZE; // premature EOF
        p += got;
        left -= (size_t) got;
    }
    return ESP_OK;
}

// Reads one chunk
// Returns ESP_OK on success; ESP_ERR_INVALID_SIZE on premature EOF; ESP_FAIL on read error.
esp_err_t FactoryOTAUpdate::http_read_chunk(esp_http_client_handle_t &client, uint8_t *dst)
{
    return http_read_exact(client, dst, CHUNK_SIZE);
}

// Reads multiple chunks
// Returns ESP_OK on success; ESP_ERR_INVALID_SIZE on premature EOF; ESP_FAIL on read error.
esp_err_t FactoryOTAUpdate::http_read_chunks(esp_http_client_handle_t &client, uint8_t *dst, int chunks)
{
    for (int i = 0; i < chunks; i++) {
        esp_err_t err = http_read_chunk(client, &dst[i * CHUNK_SIZE]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "reading chunks failed");
            return err;
        }
    }
    return ESP_OK;
}

// skips multiple chunks
esp_err_t FactoryOTAUpdate::http_skip_chunks(esp_http_client_handle_t &client, int chunks)
{
    uint8_t *dummy = (uint8_t *) MALLOC(CHUNK_SIZE);
    CHECK_ALLOC(dummy);
    for (int i = 0; i < chunks; i++) {
        esp_err_t err = http_read_chunk(client, dummy);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "skipping chunks failed");
            free(dummy);
            return err;
        }
    }
    free(dummy);
    return ESP_OK;
}

esp_err_t FactoryOTAUpdate::follow_redirect(esp_http_client_handle_t client, char *url, int url_len, redirect_ctx_t *ctx)
{
    // Exactly one request; a redirect is refused, not followed.
    //
    // This used to follow up to 8 hops, copying each Location header straight
    // into `url`. That suited GitHub, whose release assets 302 to a CDN, but
    // is_safe_firmware_url() only ever validated the URL the client sent: a
    // Location is chosen by the server, can name any host or scheme, and was
    // never re-checked, so a redirect could carry the download off the
    // allowlisted prefix. The GitLab package registry answers asset URLs
    // directly (200, or 206 for a range), measured for every published
    // factory image, so there is nothing legitimate to follow. If GitLab ever
    // starts redirecting, this fails loudly with the target in the log rather
    // than flashing from wherever it points.
    (void) url_len;
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_http_client_set_url(client, url));

    ctx->loc[0] = '\0';
    ctx->capture = true;

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ctx->capture = false;
        ESP_LOGE(TAG, "open failed: %s", esp_err_to_name(err));
        return err;
    }

    (void) esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    ctx->capture = false;

    if (status >= 300 && status < 400) {
        ESP_LOGE(TAG, "refusing redirect (status %d) to %s", status, ctx->loc[0] ? ctx->loc : "(no Location)");
        esp_http_client_close(client);
        return ESP_ERR_INVALID_RESPONSE;
    }

    if (status != 200 && status != 206) {
        ESP_LOGE(TAG, "unexpected status: %d", status);
        esp_http_client_close(client);
        return ESP_FAIL;
    }

    // OK: keep connection open for body streaming
    return ESP_OK;
}

esp_err_t FactoryOTAUpdate::do_www_update(uint8_t *data)
{
    // use internal RAM for the temp buffer (OTA writes must not come from PSRAM)
    uint8_t *buf = (uint8_t *) malloc(CHUNK_SIZE);
    CHECK_ALLOC(buf);

    // frees memory when out of scope
    MemoryGuard gc(buf);

    const esp_partition_t *www_partition =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "www");
    if (www_partition == NULL) {
        return ESP_ERR_NOT_FOUND;
    }

    // Ensure image fits into partition
    if (WWW_LEN_BYTES > www_partition->size) {
        ESP_LOGE(TAG, "WWW image larger than partition (%u > %u)", (unsigned) WWW_LEN_BYTES, (unsigned) www_partition->size);
        return ESP_ERR_INVALID_SIZE;
    }
    const uint32_t to_write = WWW_LEN_BYTES;

    // Erase the entire www partition before writing
    ESP_LOGI(TAG, "erasing www partition ...");
    ESP_ERROR_CHECK(esp_partition_erase_range(www_partition, 0, www_partition->size));
    ESP_LOGI(TAG, "erasing done");

    for (uint32_t offset = 0; offset < to_write; offset += CHUNK_SIZE) {
        // copy from PSRAM to internal RAM
        memcpy(buf, &data[offset], CHUNK_SIZE);

        // print each 64kb
        if (!(offset & 0xffff)) {
            ESP_LOGI(TAG, "flashing to %08lx", offset);
        }
        if (esp_partition_write(www_partition, offset, (const void *) buf, CHUNK_SIZE) != ESP_OK) {
            return ESP_FAIL;
        }
        addWwwBytes(CHUNK_SIZE);
    }
    return ESP_OK;
}

/*
 * Handle OTA file upload
 */
esp_err_t FactoryOTAUpdate::do_firmware_update(esp_http_client_handle_t client)
{
    // use internal RAM for temp buffer
    uint8_t *buf = (uint8_t *) malloc(CHUNK_SIZE);
    CHECK_ALLOC(buf);

    // frees memory when out of scope
    MemoryGuard gc(buf);

    esp_ota_handle_t ota_handle;
    const esp_partition_t *ota_partition = esp_ota_get_next_update_partition(NULL);
    if (!ota_partition || esp_ota_begin(ota_partition, OTA_SIZE_UNKNOWN, &ota_handle) != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed");
        return ESP_FAIL;
    }

    for (uint32_t offset = 0; offset < FW_LEN_BYTES; offset += CHUNK_SIZE) {
        esp_err_t err = http_read_chunk(client, buf);
        if (err != ESP_OK) {
            // ensure abort on any read error
            esp_ota_abort(ota_handle);
            return err;
        }

        // print each 64kb
        if (!(offset & 0xffff)) {
            ESP_LOGI(TAG, "flashing to %08lx", offset);
        }

        if (esp_ota_write(ota_handle, (const void *) buf, CHUNK_SIZE) != ESP_OK) {
            esp_ota_abort(ota_handle);
            return ESP_FAIL;
        }
        addFwBytes(CHUNK_SIZE);
    }

    // Validate and switch to new OTA image and reboot later
    if (esp_ota_end(ota_handle) != ESP_OK || esp_ota_set_boot_partition(ota_partition) != ESP_OK) {
        return ESP_FAIL;
    }

    return ESP_OK;
}

esp_err_t FactoryOTAUpdate::erase_nvs_partition()
{
    const esp_partition_t *nvs_partition =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, "nvs");
    if (!nvs_partition) {
        ESP_LOGE(TAG, "NVS partition not found!");
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "erasing NVS partition (reset to factory defaults) ...");
    esp_err_t err = esp_partition_erase_range(nvs_partition, 0, nvs_partition->size);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS erase failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "NVS partition erased successfully");
    }
    return err;
}

esp_err_t FactoryOTAUpdate::ota_update_from_factory(const char *start_url, bool keep_config)
{
    // use PSRAM for the long URL and WWW buffer
    char *url = (char *) MALLOC(URL_SIZE);
    CHECK_ALLOC(url);

    // PSRAM
    uint8_t *wwwData = (uint8_t *) MALLOC(WWW_LEN_BYTES);
    CHECK_ALLOC(wwwData);

    // calloc initializes with 0
    // PSRAM
    redirect_ctx_t *redir_ctx = (redirect_ctx_t *) CALLOC(1, sizeof(redirect_ctx_t));
    CHECK_ALLOC(redir_ctx);

    // release memory when out of scope
    MemoryGuard gcUrl(url);
    MemoryGuard gcwwwData(wwwData);
    MemoryGuard gcCtx(redir_ctx);

    strlcpy(url, start_url, URL_SIZE);

    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 60000;
    cfg.buffer_size = 8192;
    cfg.buffer_size_tx = 8192;
    cfg.keep_alive_enable = false;    // avoid keep-alive edge-cases
    cfg.disable_auto_redirect = true; // manual redirect loop
    cfg.user_agent = "ESP32-DemoDownloader/1.0";
    cfg.crt_bundle_attach = crt_bundle_attach;
    cfg.event_handler = http_evt_capture_location;
    cfg.user_data = redir_ctx; // pass per-client redirect state

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        setStep(OtaStep::ERROR, "OTA: error");
        return ESP_FAIL;
    }

    // cleans up the client when out of scope
    ClientGuard gc(&client);

    esp_http_client_set_method(client, HTTP_METHOD_GET);
    // Avoid compression so Content-Length matches bytes we read (server may still use chunked)
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    // Also make the server close after response
    esp_http_client_set_header(client, "Connection", "close");

    resetProgress();
    setStep(OtaStep::RESOLVING_URL, "OTA: resolving/following redirects");

    esp_err_t err = follow_redirect(client, url, URL_SIZE, redir_ctx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "following redirects failed");
        setStep(OtaStep::ERROR, "OTA: error");
        return err;
    }

    setStep(OtaStep::RESOLVING_URL, "OTA: final URL OK");

    // ---- Final response: stream body
    int64_t clen = esp_http_client_get_content_length(client);
    ESP_LOGI(TAG, "Final URL OK. Content-Length=%lld", (long long) clen);

    // Soft check: allow unknown (-1) or ensure at least FW+WWW bytes available.
    const int64_t min_needed = (int64_t) FW_START + (int64_t) FW_LEN_BYTES + (int64_t) WWW_LEN_BYTES;
    if (clen != -1 && clen < min_needed) {
        ESP_LOGE(TAG, "factory image too small: %lld < %lld", (long long) clen, (long long) min_needed);
        setStep(OtaStep::ERROR, "OTA: error");
        return ESP_ERR_INVALID_SIZE;
    }

    // skip first bytes to seek to the fw
    err = http_skip_chunks(client, FW_START / CHUNK_SIZE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "error reading stream");
        setStep(OtaStep::ERROR, "OTA: error");
        return err;
    }

    {
        // lock the power management module
        LockGuard g(POWER_MANAGEMENT_MODULE);

        // Shut down buck converter before starting OTA.
        // During OTA, I2C conflicts prevent the PID from working correctly.
        // Disabling hardware avoids any risk of overheating.
        // The device will reboot after the update anyway.
        POWER_MANAGEMENT_MODULE.shutdown();

        ESP_LOGI(TAG, "performing firmware update ...");

        setStep(OtaStep::UPDATING_FW, "OTA: updating firmware");

        err = do_firmware_update(client);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "firmware update failed");
            setStep(OtaStep::ERROR, "OTA: error");
            // the board is shut down: restart into the old firmware, otherwise
            // the miner stays off until someone reboots it. Wait a bit so the
            // web UI can still pick up the error state.
            vTaskDelay(pdMS_TO_TICKS(3000));
            POWER_MANAGEMENT_MODULE.restart();
            return err;
        }
        ESP_LOGI(TAG, "firmware update successful!");

        // Buffer the entire WWW into PSRAM (safer single-partition strategy)
        ESP_LOGI(TAG, "download www binary ...");

        setStep(OtaStep::DOWNLOADING_WWW, "OTA: downloading www");

        int chunks = WWW_LEN_BYTES / CHUNK_SIZE;
        for (int i = 0; i < chunks; ++i) {
            esp_err_t e = http_read_chunk(client, &wwwData[i * CHUNK_SIZE]);
            if (e != ESP_OK) {
                ESP_LOGE(TAG, "error reading www binary");
                POWER_MANAGEMENT_MODULE.restart();
                return e;
            }
            addWwwRecvBytes(CHUNK_SIZE);
        }

        ESP_LOGI(TAG, "performing www update ...");

        setStep(OtaStep::UPDATING_WWW, "OTA: updating www");

        err = do_www_update(wwwData);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "www update failed");
            // Firmware already switched; ensure deterministic state by rebooting
            POWER_MANAGEMENT_MODULE.restart();
            return err;
        }
        ESP_LOGI(TAG, "www update successful!");

        if (!keep_config) {
            setStep(OtaStep::ERASING_NVS, "OTA: erasing NVS (reset to factory defaults)");
            if (erase_nvs_partition() != ESP_OK) {
                // Non-fatal: log and continue — device will reboot anyway,
                // config reset is best-effort at this point.
                ESP_LOGW(TAG, "NVS erase failed, continuing with reboot");
            }
        }
    }

    ESP_LOGI(TAG, "Restarting System because of Firmware update complete");

    // we set the status to rebooting
    setStep(OtaStep::REBOOTING, "OTA: done, rebooting");

    // wait for 3 seconds, this makes sure the web UI saw this state
    vTaskDelay(pdMS_TO_TICKS(3000));


    POWER_MANAGEMENT_MODULE.restart();

    return ESP_OK;
}

FactoryOTAUpdate::FactoryOTAUpdate()
{
    pthread_mutex_init(&m_mutex, nullptr);
    pthread_cond_init(&m_cond, nullptr);

    m_running = false;
    m_pending = false;
    m_update_url = nullptr;
    m_fw_written = 0;
    m_www_written = 0;
    m_www_recv = 0;
    m_step = OtaStep::IDLE;
}

void FactoryOTAUpdate::taskWrapper(void *pvParameters)
{
    FactoryOTAUpdate *ota = static_cast<FactoryOTAUpdate *>(pvParameters);
    if (!ota) {
        return;
    }
    ota->task();
}

// FreeRTOS task function
void FactoryOTAUpdate::task()
{
    ESP_LOGI(TAG, "OTA task started...");

    for (;;) {
        // Wait for a pending request (use while for spurious wakeups)
        pthread_mutex_lock(&m_mutex);
        while (!m_pending) {
            pthread_cond_wait(&m_cond, &m_mutex);
        }

        // Consume the request and mark running
        char *url = m_update_url; // take ownership
        bool keep_config = m_keep_config;
        m_update_url = NULL;
        m_pending = false;
        m_running = true;
        pthread_mutex_unlock(&m_mutex);

        ESP_LOGI(TAG, "OTA update triggered.");

        if (!url) {
            ESP_LOGE(TAG, "update url is null!");
            // Clear running state and continue
            pthread_mutex_lock(&m_mutex);
            m_running = false;
            pthread_mutex_unlock(&m_mutex);
            continue;
        }

        esp_err_t err = ota_update_from_factory(url, keep_config);
        free(url);

        if (err != ESP_OK) { // NOTE: fix typo: ESP_OK (not EPS_OK)
            ESP_LOGE(TAG, "OTA update failed! Please check the log");
        }

        // Mark not running so a new trigger can be accepted
        pthread_mutex_lock(&m_mutex);
        m_running = false;
        pthread_mutex_unlock(&m_mutex);
    }
}

// --- Helper: validate the URL points at this fork's own release assets
//
// Positive validation: the URL is accepted only if it has exactly the shape a
// release asset has, and everything else is refused by not being in the
// accepted set. An earlier version did the opposite -- it refused "../",
// "/..", "%2e%2e" and "%2E%2E" and accepted the rest -- and that was
// bypassable: gitlab.com decodes and resolves the mixed spellings (".%2e",
// "%2e.", "%2e%2E", "%2E%2e") server-side, so a URL that began with the
// allowed prefix could still reach any path on the host, including another
// project's registry and the uploads area the prefix exists to exclude.
// Measured against gitlab.com, Dec 2026.
//
// After the prefix the URL must be exactly "<version>/<asset name>":
//   version  digits and dots, starting and ending with a digit, no ".."
//   name     [A-Za-z0-9._+-], not starting with '.', no ".."
// So '%', '?', '#', '\\', a second '/', control characters and non-ASCII are
// all refused without being listed. This is the same shape the pages job's
// validate_url accepts in .gitlab-ci.yml; keep the two in step.
static bool is_safe_firmware_url(const char *url)
{
    if (!url)
        return false;

    // Real asset URLs are ~120 bytes; anything near URL_SIZE is not one.
    if (strnlen(url, 512) >= 512)
        return false;

    // Must begin with one of the allowed, project-pinned prefixes. Exact
    // match: the path is case-sensitive, so a case-folded prefix is not ours.
    const char *tail = nullptr;
    for (size_t i = 0; i < sizeof(ALLOWED_FW_URL_PREFIXES) / sizeof(ALLOWED_FW_URL_PREFIXES[0]); i++) {
        const char *prefix = ALLOWED_FW_URL_PREFIXES[i];
        size_t n = strlen(prefix);
        if (strncmp(url, prefix, n) == 0) {
            tail = url + n;
            break;
        }
    }
    if (!tail)
        return false;

    // <version>/
    const char *ver = tail;
    const char *p = ver;
    while (*p && *p != '/') {
        if (!((*p >= '0' && *p <= '9') || *p == '.'))
            return false;
        ++p;
    }
    size_t vlen = (size_t) (p - ver);
    if (*p != '/' || vlen == 0)
        return false;
    if (ver[0] == '.' || ver[vlen - 1] == '.')
        return false;
    for (size_t i = 0; i + 1 < vlen; ++i) {
        if (ver[i] == '.' && ver[i + 1] == '.')
            return false;
    }

    // <asset name> -- runs to the end of the string, so a second '/' fails here
    const char *name = ++p;
    for (; *p; ++p) {
        char c = *p;
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                  c == '+' || c == '-';
        if (!ok)
            return false;
    }
    size_t nlen = (size_t) (p - name);
    if (nlen == 0 || name[0] == '.' || strstr(name, ".."))
        return false;

    return true;
}

// Map step to readable string (for logging or JSON)
static const char *stepToStr(FactoryOTAUpdate::OtaStep s)
{
    switch (s) {
    case FactoryOTAUpdate::OtaStep::IDLE:
        return "idle";
    case FactoryOTAUpdate::OtaStep::RESOLVING_URL:
        return "resolving_url";
    case FactoryOTAUpdate::OtaStep::UPDATING_FW:
        return "updating_fw";
    case FactoryOTAUpdate::OtaStep::DOWNLOADING_WWW:
        return "downloading_www";
    case FactoryOTAUpdate::OtaStep::UPDATING_WWW:
        return "updating_www";
    case FactoryOTAUpdate::OtaStep::ERASING_NVS:
        return "erasing_nvs";
    case FactoryOTAUpdate::OtaStep::REBOOTING:
        return "rebooting";
    case FactoryOTAUpdate::OtaStep::ERROR:
        return "error";
    default:
        return "unknown";
    }
}

void FactoryOTAUpdate::setStep(OtaStep s, const char *logmsg)
{
    pthread_mutex_lock(&m_mutex);
    m_step = s;
    pthread_mutex_unlock(&m_mutex);
    if (logmsg)
        ESP_LOGI(TAG, "%s", logmsg); // optional
}

void FactoryOTAUpdate::resetProgress()
{
    pthread_mutex_lock(&m_mutex);
    m_fw_written = 0;
    m_www_written = 0;
    m_step = OtaStep::IDLE;
    pthread_mutex_unlock(&m_mutex);
}

void FactoryOTAUpdate::addFwBytes(uint32_t n)
{
    pthread_mutex_lock(&m_mutex);
    m_fw_written += n;
    pthread_mutex_unlock(&m_mutex);
}

void FactoryOTAUpdate::addWwwBytes(uint32_t n)
{
    pthread_mutex_lock(&m_mutex);
    m_www_written += n;
    pthread_mutex_unlock(&m_mutex);
}

void FactoryOTAUpdate::addWwwRecvBytes(uint32_t n)
{
    pthread_mutex_lock(&m_mutex);
    m_www_recv += n;
    pthread_mutex_unlock(&m_mutex);
}

int FactoryOTAUpdate::calcProgress() const
{
    const uint64_t total = (uint64_t) FW_LEN_BYTES + (uint64_t) (2 * WWW_LEN_BYTES);
    uint64_t done = (uint64_t) m_fw_written + m_www_written + m_www_recv;
    if (done > total)
        done = total;
    int p = (total == 0) ? 0 : (int) ((done * 100ull) / total);
    if (p < 0)
        p = 0;
    if (p > 100)
        p = 100;
    return p;
}

void FactoryOTAUpdate::getStatus(OtaStatus *out)
{
    if (!out)
        return;
    pthread_mutex_lock(&m_mutex);
    out->pending = m_pending;
    out->running = m_running;
    out->step = m_step;
    out->progress = calcProgress();
    pthread_mutex_unlock(&m_mutex);
}

bool FactoryOTAUpdate::trigger(const char *url, bool keep_config)
{
    if (!url || !*url)
        return false;
    pthread_mutex_lock(&m_mutex);
    if (m_running || m_pending) {
        pthread_mutex_unlock(&m_mutex);
        return false;
    }

    char *copy = strdup(url);
    if (!copy) {
        pthread_mutex_unlock(&m_mutex);
        return false;
    }

    free(m_update_url);
    m_update_url = copy;
    m_keep_config = keep_config;
    m_pending = true;

    pthread_cond_signal(&m_cond);
    pthread_mutex_unlock(&m_mutex);
    return true;
}

/*
 * Handle OTA update from a release-asset URL
 * Expects JSON body:
 *   {"url": "https://gitlab.com/api/v4/projects/89926810/packages/generic/firmware/<version>/<factory asset>"}
 * Only that package-registry shape is accepted; see is_safe_firmware_url(). (Not
 * the /-/project/89926810/uploads/ form: that area is writable by any signed-in user.)
 */
esp_err_t POST_OTA_update_from_url(httpd_req_t *req)
{
    // close connection when out of scope
    ConGuard g(http_server, req);

    ESP_LOGI(TAG, "=== POST_OTA_update_from_url called ===");

    if (is_network_allowed(req) != ESP_OK) {
        ESP_LOGE(TAG, "Network not allowed");
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    ESP_LOGI(TAG, "Network allowed, content_len=%d", req->content_len);

    if (validateOTP(req) != ESP_OK) {
        return ESP_FAIL;
    }

    // Read body into PSRAM or heap buffer
    if (req->content_len <= 0 || req->content_len > 4096) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body too large or empty");
    }

    size_t need = (size_t) req->content_len;
    char *buf = (char *) MALLOC(need + 1);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");

    size_t off = 0;
    while (off < need) {
        int n = httpd_req_recv(req, buf + off, (int) (need - off));
        if (n <= 0) {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv failed");
        }
        off += (size_t) n;
    }
    buf[off] = '\0';

    PSRAMAllocator allocator;
    JsonDocument doc(&allocator);

    // Parse the JSON payload
    DeserializationError error = deserializeJson(doc, buf);
    free(buf); // buffer no longer needed
    if (error) {
        ESP_LOGE(TAG, "JSON parsing failed: %s", error.c_str());
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    }

    const char *url = doc["url"] | (const char *) nullptr;
    if (!url) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "`url` missing");
    }

    // keep_config defaults to true (safe default: don't wipe config unless explicitly requested)
    bool keep_config = doc["keep_config"] | true;

    // Validate URL
    if (!is_safe_firmware_url(url)) {
        ESP_LOGE(TAG, "Rejected URL: %s", url);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid or unsafe URL");
    }

    // Start OTA (non-blocking)
    ESP_LOGI(TAG, "starting OTA update for URL: %s (keep_config=%d)", url, (int) keep_config);
    bool ok = FACTORY_OTA_UPDATER.trigger(url, keep_config);
    if (!ok) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_send(req, "{\"status\":\"busy\"}", HTTPD_RESP_USE_STRLEN);
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_status(req, "202 Accepted");
    const char *resp = "{\"status\":\"started\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t GET_OTA_status(httpd_req_t *req)
{
    // close connection when out of scope
    ConGuard g(http_server, req);

    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");

    FactoryOTAUpdate::OtaStatus s = {};
    FACTORY_OTA_UPDATER.getStatus(&s);

    // step as string
    const char *step = stepToStr(s.step);

    char json[160];
    int n = snprintf(json, sizeof(json), "{\"pending\":%s,\"running\":%s,\"step\":\"%s\",\"progress\":%d}",
                     s.pending ? "true" : "false", s.running ? "true" : "false", step, s.progress);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, n);
}
