function sleep(ms: number): Promise<void> {
  if (ms <= 0) return Promise.resolve();
  return new Promise((resolve) => setTimeout(resolve, ms));
}

/**
 * Polite limiter enforcing both a minimum spacing between starts and max concurrency,
 * plus dynamic Retry-After / backoff windows.
 */
export class PoliteLimiter {
  private active = 0;
  private nextAllowedAt = 0;
  private readonly queue: Array<() => void> = [];
  private scheduling = false;

  constructor(
    private readonly minIntervalMs: number,
    private readonly maxConcurrency: number,
  ) {}

  /** Pushes back the earliest next request time (e.g. after HTTP 429 + Retry-After). */
  backoff(ms: number): void {
    const target = Date.now() + Math.max(0, ms);
    if (target > this.nextAllowedAt) {
      this.nextAllowedAt = target;
    }
  }

  async schedule<T>(fn: () => Promise<T>): Promise<T> {
    await this.acquire();
    try {
      return await fn();
    } finally {
      this.release();
    }
  }

  private acquire(): Promise<void> {
    return new Promise((resolve) => {
      this.queue.push(resolve);
      this.pump();
    });
  }

  private release(): void {
    this.active = Math.max(0, this.active - 1);
    this.pump();
  }

  private pump(): void {
    if (this.scheduling) return;
    if (this.active >= this.maxConcurrency || this.queue.length === 0) return;

    const now = Date.now();
    const waitMs = Math.max(0, this.nextAllowedAt - now);

    if (waitMs > 0) {
      this.scheduling = true;
      void sleep(waitMs).then(() => {
        this.scheduling = false;
        this.pump();
      });
      return;
    }

    const next = this.queue.shift();
    if (!next) return;
    this.active += 1;
    this.nextAllowedAt = Date.now() + this.minIntervalMs;
    next();

    if (this.active < this.maxConcurrency && this.queue.length > 0) {
      this.pump();
    }
  }
}

/**
 * Combines a global concurrency cap with per-hostname polite rate limiters.
 */
export class PerHostRateLimiter {
  private readonly globalLimiter: PoliteLimiter;
  private readonly hostLimiters = new Map<string, { limiter: PoliteLimiter; lastUsed: number }>();

  constructor(
    private readonly perHostMinIntervalMs: number,
    private readonly perHostMaxConcurrency: number,
    globalMaxConcurrency: number,
  ) {
    this.globalLimiter = new PoliteLimiter(0, globalMaxConcurrency);
  }

  private getHostLimiter(host: string): PoliteLimiter {
    const key = host.toLowerCase();
    const existing = this.hostLimiters.get(key);
    if (existing) {
      existing.lastUsed = Date.now();
      return existing.limiter;
    }

    // Evict stale entries if map grows large
    if (this.hostLimiters.size > 500) {
      const cutoff = Date.now() - 30 * 60_000;
      for (const [k, v] of this.hostLimiters) {
        if (v.lastUsed < cutoff) this.hostLimiters.delete(k);
      }
    }

    const limiter = new PoliteLimiter(this.perHostMinIntervalMs, this.perHostMaxConcurrency);
    this.hostLimiters.set(key, { limiter, lastUsed: Date.now() });
    return limiter;
  }

  backoffHost(host: string, ms: number): void {
    this.getHostLimiter(host).backoff(ms);
  }

  async schedule<T>(host: string, fn: () => Promise<T>): Promise<T> {
    const hostLimiter = this.getHostLimiter(host);
    return this.globalLimiter.schedule(() => hostLimiter.schedule(fn));
  }
}

export function parseRetryAfterMs(headerValue: string | null, maxMs = 30_000): number | null {
  if (!headerValue) return null;
  const trimmed = headerValue.trim();
  const seconds = Number(trimmed);
  if (Number.isFinite(seconds) && seconds >= 0) {
    return Math.min(seconds * 1000, maxMs);
  }
  const dateMs = Date.parse(trimmed);
  if (Number.isFinite(dateMs)) {
    return Math.min(Math.max(0, dateMs - Date.now()), maxMs);
  }
  return null;
}
