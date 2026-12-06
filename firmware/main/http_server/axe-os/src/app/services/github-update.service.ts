import { HttpClient } from '@angular/common/http';
import { Injectable } from '@angular/core';
import { Observable, EMPTY } from 'rxjs';
import { map, expand, scan, takeWhile, last } from 'rxjs/operators';

// NAMING: this fork is hosted on GitLab, but the service class and the
// release/asset interfaces below keep their original GitHub names, because the
// settings page, the update panel and their specs all import these symbols.
// The shapes below are what the UI consumes; GitLab's own response shape is
// `GitlabRelease`, and `toRelease()` is the single place the two meet.

interface GithubAsset {
  id: number;
  name: string;
  browser_download_url: string;
  size: number;
}

export interface GithubRelease {
  id: number;
  tag_name: string;
  name: string;
  prerelease: boolean;
  body: string;
  published_at: string;
  assets: GithubAsset[];
  isLatest?: boolean;
}

/**
 * A release as GitLab returns it from GET /projects/:id/releases.
 * See https://docs.gitlab.com/api/releases/
 */
interface GitlabAssetLink {
  name: string;
  url: string;
  direct_asset_url?: string;
}

interface GitlabRelease {
  tag_name: string;
  name: string;
  description: string | null;
  released_at: string;
  created_at: string;
  assets?: { links?: GitlabAssetLink[] };
}

export interface VersionComparison {
  isNewer: boolean;
  isSame: boolean;
  isOlder: boolean;
  currentVersion: string;
  latestVersion: string;
}

export enum UpdateStatus {
  UP_TO_DATE = 'up-to-date',
  UPDATE_AVAILABLE = 'update-available',
  OUTDATED = 'outdated',
  UNKNOWN = 'unknown'
}

@Injectable({
  providedIn: 'root'
})
export class GithubUpdateService {

  // This is a fork (NerdQAxe Quad Miner). Point the in-UI update checker at OUR
  // releases so the settings panel reports our version (not upstream's), and so
  // "Install from release" flashes OUR firmware -- flashing an upstream image
  // would wipe the quad-pool fork.
  //
  // Pinned to the numeric project id, not the namespace path: a project can be
  // renamed or moved and the id cannot. The device-side allowlist in
  // handler_ota_factory.cpp is pinned to the same id, and the two have to agree
  // or every "Install from release" fails as an unsafe URL.
  private readonly baseReleasesUrl =
    'https://gitlab.com/api/v4/projects/89926810/releases';

  // GitLab releases carry no "prerelease" flag. Its `upcoming_release` field
  // means "the release date is in the future", which is a different thing, so
  // derive the flag from the tag -- the same thing the stable/prerelease filter
  // already keyed on before this moved off GitHub.
  private static readonly PRERELEASE_TAG = /-(rc|alpha|beta|pre)/i;

  constructor(
    private httpClient: HttpClient
  ) { }

  /**
   * GitLab identifies a release by its tag and returns no numeric id, but the
   * settings panel uses one as the dropdown value and to re-match the selected
   * release after a refetch. Derive a deterministic 32-bit FNV-1a hash of the
   * tag: tags are unique within a project, and the same tag always hashes to
   * the same id, so a selection survives a refetch.
   */
  private stableId(key: string): number {
    let h = 0x811c9dc5;
    for (let i = 0; i < key.length; i++) {
      h ^= key.charCodeAt(i);
      h = Math.imul(h, 0x01000193);
    }
    return h >>> 0;
  }

  /** Adapt one GitLab release to the shape the UI consumes. */
  private toRelease(r: GitlabRelease): GithubRelease {
    const links = r.assets?.links ?? [];
    return {
      id: this.stableId(r.tag_name),
      tag_name: r.tag_name,
      name: r.name || r.tag_name,
      prerelease: GithubUpdateService.PRERELEASE_TAG.test(r.tag_name),
      body: r.description ?? '',
      published_at: r.released_at || r.created_at,
      assets: links.map(l => ({
        id: this.stableId(`${r.tag_name}/${l.name}`),
        name: l.name,
        // Deliberately `url` and not `direct_asset_url`. This URL is handed
        // to the device, and the device only accepts package-registry URLs
        // pinned to this project's numeric id (see ALLOWED_FW_URL_PREFIXES in
        // handler_ota_factory.cpp, and the reason the project upload area is
        // NOT trusted). For a registry asset `url` is exactly that, and it
        // answers without a redirect; direct_asset_url is a namespace path
        // that 302s. An asset published anywhere else will be listed here and
        // then refused by the device.
        browser_download_url: l.url,
        // GitLab asset links carry no size, and nothing in the UI reads it.
        size: 0
      }))
    };
  }

  /** Fetch a single page of releases */
  private fetchReleasePage(page: number, perPage = 50): Observable<GithubRelease[]> {
    const url = `${this.baseReleasesUrl}?per_page=${perPage}&page=${page}`;
    return this.httpClient.get<GitlabRelease[]>(url).pipe(
      map(releases => releases.map(r => this.toRelease(r)))
    );
  }

  /**
   * Fetch releases of ONE type (stable or prerelease) until we have
   * at least `targetCount` items or there are no more pages.
   */
  private loadReleasesOfType(
    includePrereleases: boolean,
    targetCount = 10,
    maxPages = 10,
    perPage = 50
  ): Observable<GithubRelease[]> {
    // toRelease() already folded the tag check into `prerelease`, so this is
    // now the one place the distinction is made.
    const matchesType = (r: GithubRelease) =>
      includePrereleases ? r.prerelease : !r.prerelease;

    // start with page 1
    return this.fetchReleasePage(1, perPage).pipe(
      expand((releases, index) => {
        const nextPage = index + 2; // index starts at 0 (page 1)
        const isLastPage = releases.length < perPage;
        const reachedMaxPages = nextPage > maxPages;

        if (isLastPage || reachedMaxPages) {
          return EMPTY;
        }

        return this.fetchReleasePage(nextPage, perPage);
      }),
      // accumulate only matching releases
      scan((acc, releases) => {
        const filtered = releases.filter(matchesType);
        return acc.concat(filtered);
      }, [] as GithubRelease[]),
      // keep collecting until we have enough
      takeWhile(acc => acc.length < targetCount, true),
      // emit the last accumulated array
      last(),
      // cap at the requested count
      map(acc => acc.slice(0, targetCount))
    );
  }

  /**
   * Fetch either:
   *  - up to 10 stable releases (includePrereleases = false)
   *  - up to 10 prereleases (includePrereleases = true)
   *
   * Pages are loaded until enough releases of the requested type are found or
   * there are none left.
   */
  public getReleases(includePrereleases = false): Observable<GithubRelease[]> {
    // GitLab returns releases newest-first (by released_at), so the first
    // stable entry IS the latest stable release. That drops the second request
    // the GitHub version needed: GitLab has no /releases/latest that returns
    // the release as JSON, only a redirect to the release page.
    return this.loadReleasesOfType(includePrereleases, 10, 10, 50).pipe(
      map((releases: GithubRelease[]) =>
        releases.map((r, i) => ({
          ...r,
          isLatest: !includePrereleases && i === 0
        }))
      )
    );
  }

  /**
   * Compare two semantic versions
   * Returns: 1 if v1 > v2, -1 if v1 < v2, 0 if equal
   */
  public compareVersions(v1: string, v2: string): number {
    // Remove 'v' prefix if present
    const cleanV1 = v1.replace(/^v/, '');
    const cleanV2 = v2.replace(/^v/, '');

    const parts1 = cleanV1.split('.').map(p => parseInt(p) || 0);
    const parts2 = cleanV2.split('.').map(p => parseInt(p) || 0);

    for (let i = 0; i < Math.max(parts1.length, parts2.length); i++) {
      const p1 = parts1[i] || 0;
      const p2 = parts2[i] || 0;

      if (p1 > p2) return 1;
      if (p1 < p2) return -1;
    }

    return 0;
  }

  /**
   * Compare current version with latest release
   */
  public getVersionComparison(currentVersion: string, latestRelease: GithubRelease): VersionComparison {
    const comparison = this.compareVersions(currentVersion, latestRelease.tag_name);

    return {
      isNewer: comparison > 0,
      isSame: comparison === 0,
      isOlder: comparison < 0,
      currentVersion,
      latestVersion: latestRelease.tag_name
    };
  }

  /**
   * Get update status based on version comparison
   */
  public getUpdateStatus(currentVersion: string, latestRelease: GithubRelease | null): UpdateStatus {
    if (!latestRelease) {
      return UpdateStatus.UNKNOWN;
    }

    const comparison = this.compareVersions(currentVersion, latestRelease.tag_name);

    if (comparison === 0) {
      return UpdateStatus.UP_TO_DATE;
    } else if (comparison < 0) {
      return UpdateStatus.UPDATE_AVAILABLE;
    } else {
      return UpdateStatus.OUTDATED;
    }
  }

  /**
   * Download firmware directly from the release host
   */
  public downloadFirmware(url: string): Observable<any> {
    return this.httpClient.get(url, {
      responseType: 'blob',
      reportProgress: true,
      observe: 'events'
    });
  }

  /**
   * Get changelog formatted as HTML
   */
  public getChangelog(release: GithubRelease): string {
    if (!release.body) {
      return 'No changelog available';
    }

    // Convert markdown to basic HTML (simple conversion)
    return release.body
      .replace(/### (.*)/g, '<h4>$1</h4>')
      .replace(/## (.*)/g, '<h3>$1</h3>')
      .replace(/# (.*)/g, '<h2>$1</h2>')
      .replace(/\*\*(.*?)\*\*/g, '<strong>$1</strong>')
      .replace(/\*(.*?)\*/g, '<em>$1</em>')
      .replace(/\n/g, '<br>');
  }

  /**
   * Find asset in release by filename
   */
  public findAsset(release: GithubRelease, filename: string): GithubAsset | undefined {
    return release.assets.find(asset => asset.name === filename);
  }


}
