import { FetchError, type WebFetcher } from "./fetcher.js";

export interface FindRequest {
  docId?: string;
  url?: string;
  refId?: string;
  pattern: string;
  regex?: boolean;
  caseSensitive?: boolean;
  contextLines?: number;
  maxMatches?: number;
  maxLineChars?: number;
  raw?: boolean;
}

export interface FindMatch {
  line: number;
  start_line: number;
  end_line: number;
  line_truncated: boolean;
  excerpt: string;
}

export interface FindResponse {
  doc_id: string;
  title: string;
  final_url: string;
  pattern: string;
  total_matches: number;
  returned_matches: number;
  total_lines: number;
  any_line_truncated: boolean;
  cache_hit: boolean;
  matches: FindMatch[];
}

/**
 * Windows a long line around `matchStart..matchEnd` cleanly on word boundaries,
 * explicitly adding `…` markers whenever text is omitted.
 */
function windowLine(
  line: string,
  maxChars: number,
  matchRange?: { start: number; end: number },
): { text: string; truncated: boolean } {
  if (line.length <= maxChars) {
    return { text: line, truncated: false };
  }

  let winStart = 0;
  let winEnd = maxChars;

  if (matchRange) {
    const center = Math.floor((matchRange.start + matchRange.end) / 2);
    winStart = Math.max(0, center - Math.floor(maxChars / 2));
    winEnd = winStart + maxChars;
    if (winEnd > line.length) {
      winEnd = line.length;
      winStart = Math.max(0, winEnd - maxChars);
    }
  }

  const clipLeft = winStart > 0;
  const clipRight = winEnd < line.length;

  // Nudge boundaries onto whitespace so we don't slice words in half
  if (clipLeft) {
    const nextSpace = line.indexOf(" ", winStart);
    if (nextSpace !== -1 && nextSpace < winStart + 25 && (!matchRange || nextSpace < matchRange.start)) {
      winStart = nextSpace + 1;
    }
  }
  if (clipRight) {
    const prevSpace = line.lastIndexOf(" ", winEnd);
    if (prevSpace > winEnd - 25 && (!matchRange || prevSpace >= matchRange.end)) {
      winEnd = prevSpace;
    }
  }

  const slice = line.slice(winStart, winEnd).trim();
  return {
    text: `${clipLeft ? "…" : ""}${slice}${clipRight ? "…" : ""}`,
    truncated: true,
  };
}

export async function findInDocument(
  fetcher: WebFetcher,
  req: FindRequest,
): Promise<FindResponse> {
  const pattern = req.pattern;
  if (!pattern || pattern.length === 0) {
    throw new FetchError("Pattern must be non-empty", "invalid_pattern", false);
  }
  if (pattern.length > 200) {
    throw new FetchError("Pattern is too long (max 200 chars)", "invalid_pattern", false);
  }

  let locateMatch: (line: string) => { start: number; end: number } | null;
  if (req.regex) {
    let re: RegExp;
    try {
      re = new RegExp(pattern, req.caseSensitive ? "" : "i");
    } catch (err) {
      throw new FetchError(
        `Invalid regex pattern: ${err instanceof Error ? err.message : String(err)}`,
        "invalid_pattern",
        false,
      );
    }
    locateMatch = (line) => {
      const m = re.exec(line);
      if (!m || m.index === undefined) return null;
      return { start: m.index, end: m.index + m[0].length };
    };
  } else {
    const needle = req.caseSensitive ? pattern : pattern.toLowerCase();
    locateMatch = (line) => {
      const hay = req.caseSensitive ? line : line.toLowerCase();
      const idx = hay.indexOf(needle);
      if (idx === -1) return null;
      return { start: idx, end: idx + needle.length };
    };
  }

  const contextLines = Math.min(Math.max(req.contextLines ?? 2, 0), 8);
  const maxMatches = Math.min(Math.max(req.maxMatches ?? 10, 1), 30);
  const maxLineChars = Math.min(Math.max(req.maxLineChars ?? 320, 80), 1_200);

  const { doc, cacheHit } = await fetcher.resolveAndLoadDocument({
    docId: req.docId,
    url: req.url,
    refId: req.refId,
  });

  const lines = req.raw ? doc.raw_lines : doc.lines;
  const hits: Array<{ idx: number; range: { start: number; end: number } }> = [];

  for (let i = 0; i < lines.length; i++) {
    const range = locateMatch(lines[i] ?? "");
    if (range) {
      hits.push({ idx: i, range });
    }
  }

  const matches: FindMatch[] = [];
  let lastEnd = -1;
  let anyLineTruncated = false;

  for (const hit of hits) {
    if (matches.length >= maxMatches) break;
    if (hit.idx <= lastEnd) continue;

    const startIdx = Math.max(0, hit.idx - contextLines);
    const endIdx = Math.min(lines.length - 1, hit.idx + contextLines);
    lastEnd = endIdx;

    const excerptLines: string[] = [];
    let matchLineTruncated = false;
    for (let j = startIdx; j <= endIdx; j++) {
      const isMatchLine = j === hit.idx;
      const marker = isMatchLine ? ">" : " ";
      const windowed = windowLine(
        lines[j] ?? "",
        maxLineChars,
        isMatchLine ? hit.range : undefined,
      );
      if (windowed.truncated) {
        matchLineTruncated = true;
        anyLineTruncated = true;
      }
      excerptLines.push(`${marker}L${j + 1}: ${windowed.text}`);
    }

    matches.push({
      line: hit.idx + 1,
      start_line: startIdx + 1,
      end_line: endIdx + 1,
      line_truncated: matchLineTruncated,
      excerpt: excerptLines.join("\n"),
    });
  }

  return {
    doc_id: doc.doc_id,
    title: doc.title,
    final_url: doc.final_url,
    pattern,
    total_matches: hits.length,
    returned_matches: matches.length,
    total_lines: lines.length,
    any_line_truncated: anyLineTruncated,
    cache_hit: cacheHit,
    matches,
  };
}
