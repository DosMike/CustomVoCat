interface CacheEntry<T> {
  value: T;
  expiresAt: number;
  storedAt: number;
}

/**
 * Bounded LRU + TTL cache with in-flight request coalescing.
 * Identical concurrent requests share a single upstream call.
 */
export class CoalescingTtlCache<T> {
  private readonly store = new Map<string, CacheEntry<T>>();
  private readonly inFlight = new Map<string, Promise<T>>();

  constructor(
    private readonly ttlMs: number,
    private readonly maxEntries: number,
  ) {}

  get(key: string): { value: T; storedAt: number } | undefined {
    const entry = this.store.get(key);
    if (!entry) return undefined;
    if (Date.now() > entry.expiresAt) {
      this.store.delete(key);
      return undefined;
    }
    // Refresh LRU order
    this.store.delete(key);
    this.store.set(key, entry);
    return { value: entry.value, storedAt: entry.storedAt };
  }

  set(key: string, value: T, ttlOverrideMs?: number): number {
    const ttl = ttlOverrideMs ?? this.ttlMs;
    const now = Date.now();
    if (ttl <= 0) return now;

    if (this.store.has(key)) {
      this.store.delete(key);
    } else if (this.store.size >= this.maxEntries) {
      const oldestKey = this.store.keys().next().value;
      if (oldestKey !== undefined) {
        this.store.delete(oldestKey);
      }
    }

    this.store.set(key, {
      value,
      storedAt: now,
      expiresAt: now + ttl,
    });
    return now;
  }

  async getOrLoad(
    key: string,
    loader: () => Promise<T>,
    options?: { bypassCache?: boolean; ttlOverrideMs?: number },
  ): Promise<{ value: T; cacheHit: boolean; storedAt: number }> {
    if (!options?.bypassCache) {
      const cached = this.get(key);
      if (cached) {
        return { value: cached.value, cacheHit: true, storedAt: cached.storedAt };
      }
    }

    const pending = this.inFlight.get(key);
    if (pending) {
      const value = await pending;
      return { value, cacheHit: false, storedAt: Date.now() };
    }

    const promise = loader()
      .then((value) => {
        this.set(key, value, options?.ttlOverrideMs);
        return value;
      })
      .finally(() => {
        this.inFlight.delete(key);
      });

    this.inFlight.set(key, promise);
    const value = await promise;
    return { value, cacheHit: false, storedAt: Date.now() };
  }

  clear(): void {
    this.store.clear();
  }

  get size(): number {
    return this.store.size;
  }
}
