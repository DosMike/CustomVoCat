import dns from "node:dns/promises";
import net from "node:net";

/**
 * Known analytics/tracking parameters that do not alter page content.
 * Content-bearing parameters (id, v, page, q, tab, version, etc.) are intentionally preserved.
 */
const TRACKING_PARAMS = new Set([
  "fbclid",
  "gclid",
  "gbraid",
  "wbraid",
  "dclid",
  "msclkid",
  "mc_cid",
  "mc_eid",
  "mkt_tok",
  "trk",
  "trkinfo",
  "igshid",
  "si",
  "spm",
  "yclid",
  "_hsenc",
  "_hsmi",
  "hsctatracking",
  "vero_conv",
  "vero_id",
  "oly_enc_id",
  "oly_anon_id",
  "wickedid",
  "ref_src",
  "ref_url",
  "feature",
]);

export function isTrackingParam(name: string): boolean {
  const lower = name.toLowerCase();
  if (lower.startsWith("utm_")) return true;
  if (lower.startsWith("pk_")) return true;
  if (lower.startsWith("mtm_")) return true;
  return TRACKING_PARAMS.has(lower);
}

/**
 * Strips known tracking parameters while preserving the original semantic URL.
 */
export function cleanUrl(rawUrl: string): string {
  try {
    const u = new URL(rawUrl);
    const toDelete: string[] = [];
    for (const key of u.searchParams.keys()) {
      if (isTrackingParam(key)) {
        toDelete.push(key);
      }
    }
    for (const key of toDelete) {
      u.searchParams.delete(key);
    }
    u.hash = "";
    return u.toString();
  } catch {
    return rawUrl;
  }
}

/**
 * Computes a canonical deduplication key for search results:
 * - ignores http vs https
 * - ignores leading www.
 * - strips known tracking query params and sorts remaining params
 * - collapses trailing slashes and `.md` / `.html` mirror suffixes (e.g. /tools vs /tools.md)
 */
export function canonicalDedupeKey(rawUrl: string): string {
  try {
    const u = new URL(cleanUrl(rawUrl));
    const host = u.hostname.toLowerCase().replace(/^www\./, "");
    let pathname = u.pathname.replace(/\/+$/, "") || "/";
    // Treat `/foo/bar.md` and `/foo/bar` as duplicates (observed in Claude reference!)
    if (pathname.endsWith(".md") && pathname.length > 3) {
      pathname = pathname.slice(0, -3);
    } else if (pathname.endsWith("/index.html")) {
      pathname = pathname.slice(0, -"/index.html".length) || "/";
    }
    const params = Array.from(u.searchParams.entries()).sort(([a], [b]) => a.localeCompare(b));
    const query = params.map(([k, v]) => `${k}=${v}`).join("&");
    return `${host}${pathname}${query ? `?${query}` : ""}`;
  } catch {
    return rawUrl.trim().toLowerCase();
  }
}

export function extractDomain(rawUrl: string): string {
  try {
    return new URL(rawUrl).hostname.toLowerCase().replace(/^www\./, "");
  } catch {
    return "";
  }
}

export function normalizeDomainRule(domain: string): string {
  let d = domain.trim().toLowerCase();
  d = d.replace(/^https?:\/\//, "");
  d = d.split("/")[0] ?? d;
  d = d.replace(/^www\./, "");
  d = d.replace(/^\.+|\.+$/g, "");
  return d;
}

export function matchesDomainRule(hostname: string, rule: string): boolean {
  const cleanHost = hostname.toLowerCase().replace(/^www\./, "");
  const cleanRule = normalizeDomainRule(rule);
  if (!cleanRule) return false;
  return cleanHost === cleanRule || cleanHost.endsWith(`.${cleanRule}`);
}

export function matchesDomainFilters(
  rawUrl: string,
  includeDomains?: string[],
  excludeDomains?: string[],
): boolean {
  const host = extractDomain(rawUrl);
  if (!host) return false;

  if (includeDomains && includeDomains.length > 0) {
    const included = includeDomains.some((d) => matchesDomainRule(host, d));
    if (!included) return false;
  }

  if (excludeDomains && excludeDomains.length > 0) {
    const excluded = excludeDomains.some((d) => matchesDomainRule(host, d));
    if (excluded) return false;
  }

  return true;
}

/**
 * Checks whether an IPv4 or IPv6 address belongs to a private, loopback,
 * link-local, metadata, multicast, or otherwise non-public range.
 */
export function isPrivateOrReservedIp(ip: string): boolean {
  const ipVersion = net.isIP(ip);
  if (ipVersion === 4) {
    const parts = ip.split(".").map((n) => Number.parseInt(n, 10));
    if (parts.length !== 4 || parts.some((n) => Number.isNaN(n))) return true;
    const [a, b] = parts;
    if (a === 0) return true; // 0.0.0.0/8
    if (a === 10) return true; // 10.0.0.0/8
    if (a === 100 && b >= 64 && b <= 127) return true; // 100.64.0.0/10 CGNAT
    if (a === 127) return true; // 127.0.0.0/8 loopback
    if (a === 169 && b === 254) return true; // 169.254.0.0/16 link-local & cloud metadata
    if (a === 172 && b >= 16 && b <= 31) return true; // 172.16.0.0/12
    if (a === 192 && b === 168) return true; // 192.168.0.0/16
    if (a === 192 && b === 0 && parts[2] === 0) return true; // 192.0.0.0/24
    if (a === 192 && b === 0 && parts[2] === 2) return true; // TEST-NET-1
    if (a === 198 && (b === 18 || b === 19)) return true; // 198.18.0.0/15
    if (a >= 224) return true; // multicast & reserved
    return false;
  }

  if (ipVersion === 6) {
    const lower = ip.toLowerCase();
    if (lower === "::" || lower === "::1") return true;
    // IPv4-mapped IPv6 addresses like ::ffff:127.0.0.1
    if (lower.startsWith("::ffff:")) {
      const mapped = lower.slice("::ffff:".length);
      if (net.isIP(mapped) === 4) return isPrivateOrReservedIp(mapped);
    }
    if (lower.startsWith("fc") || lower.startsWith("fd")) return true; // fc00::/7 ULA
    if (lower.startsWith("fe8") || lower.startsWith("fe9") || lower.startsWith("fea") || lower.startsWith("feb")) {
      return true; // fe80::/10 link-local
    }
    if (lower.startsWith("ff")) return true; // multicast
    return false;
  }

  return true;
}

const BLOCKED_HOSTNAMES = new Set([
  "localhost",
  "localhost.localdomain",
  "searxng",
  "metadata.google.internal",
  "metadata",
]);

export class UnsafeUrlError extends Error {
  readonly code = "unsafe_url";
  readonly retryable = false;
  constructor(message: string) {
    super(message);
    this.name = "UnsafeUrlError";
  }
}

/**
 * Validates scheme (http/https only) and ensures the hostname does not resolve
 * to private/internal/loopback/link-local addresses (SSRF protection).
 */
export async function assertSafeUrl(
  rawUrl: string,
  options?: { allowPrivateNetwork?: boolean },
): Promise<URL> {
  let parsed: URL;
  try {
    parsed = new URL(rawUrl);
  } catch {
    throw new UnsafeUrlError(`Invalid URL: ${rawUrl}`);
  }

  if (parsed.protocol !== "http:" && parsed.protocol !== "https:") {
    throw new UnsafeUrlError(`Blocked URL scheme "${parsed.protocol}" (only http/https allowed)`);
  }

  if (parsed.username || parsed.password) {
    throw new UnsafeUrlError("Blocked URL containing embedded credentials");
  }

  if (options?.allowPrivateNetwork) {
    return parsed;
  }

  const host = parsed.hostname.toLowerCase().replace(/^\[|\]$/g, "");
  if (
    BLOCKED_HOSTNAMES.has(host) ||
    host.endsWith(".localhost") ||
    host.endsWith(".local") ||
    host.endsWith(".internal") ||
    !host.includes(".") && net.isIP(host) === 0
  ) {
    throw new UnsafeUrlError(`Blocked internal or non-public host "${host}"`);
  }

  if (net.isIP(host) !== 0) {
    if (isPrivateOrReservedIp(host)) {
      throw new UnsafeUrlError(`Blocked private/reserved IP address "${host}"`);
    }
    return parsed;
  }

  let addresses: Array<{ address: string; family: number }>;
  try {
    addresses = await dns.lookup(host, { all: true, verbatim: true });
  } catch (err) {
    throw new UnsafeUrlError(
      `DNS lookup failed for "${host}": ${err instanceof Error ? err.message : String(err)}`,
    );
  }

  if (addresses.length === 0) {
    throw new UnsafeUrlError(`DNS lookup returned no addresses for "${host}"`);
  }

  for (const addr of addresses) {
    if (isPrivateOrReservedIp(addr.address)) {
      throw new UnsafeUrlError(
        `Blocked host "${host}" resolving to private/reserved IP ${addr.address}`,
      );
    }
  }

  return parsed;
}
