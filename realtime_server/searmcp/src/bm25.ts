export interface RankedPassage {
  start_line: number;
  end_line: number;
  heading: string | null;
  score: number;
  text: string;
}

const STOPWORDS = new Set([
  "a", "an", "and", "are", "as", "at", "be", "but", "by", "for", "from",
  "has", "have", "in", "is", "it", "of", "on", "or", "that", "the", "this",
  "to", "was", "were", "will", "with", "what", "when", "where", "which", "who",
  "how", "can", "do", "does", "not", "no", "we", "you", "your", "their", "its",
  // Common German stopwords
  "der", "die", "das", "ein", "eine", "einen", "einem", "einer", "und", "oder",
  "aber", "in", "im", "auf", "aus", "mit", "von", "zu", "zum", "zur", "für",
  "ist", "sind", "war", "werden", "wird", "hat", "haben", "nicht", "wie", "was",
  "bei", "nach", "über", "unter", "durch", "als", "auch", "noch", "nur", "sehr",
]);

export function tokenize(text: string): string[] {
  const raw = text
    .toLowerCase()
    .normalize("NFKC")
    .match(/[\p{L}\p{N}_-]+/gu);
  if (!raw) return [];
  const tokens: string[] = [];
  for (const tok of raw) {
    if (tok.length <= 1) continue;
    if (STOPWORDS.has(tok)) continue;
    tokens.push(tok);
    if (tok.includes("-") || tok.includes("_")) {
      for (const part of tok.split(/[-_]+/)) {
        if (part.length > 1 && !STOPWORDS.has(part)) {
          tokens.push(part);
        }
      }
    }
  }
  return tokens;
}

interface Chunk {
  startLine: number; // 1-based
  endLine: number; // 1-based inclusive
  heading: string | null;
  text: string;
  tokens: string[];
}

function trimOnWordBoundary(text: string, maxChars: number): string {
  if (text.length <= maxChars) return text;
  if (maxChars <= 20) return `${text.slice(0, Math.max(1, maxChars - 1))}…`;
  const cut = text.slice(0, maxChars - 1);
  const lastSpace = cut.lastIndexOf(" ");
  const clean = lastSpace > maxChars * 0.65 ? cut.slice(0, lastSpace) : cut;
  return `${clean.trimEnd()}…`;
}

/**
 * Splits Markdown/text into focused structural chunks under headings.
 * - Never splits inside fenced code blocks (``` ... ```).
 * - Keeps headings and definition terms (**term** followed by `: description`) bound to their bodies.
 * - Keeps distinct prose paragraphs separate so BM25 doesn't drag unrelated prose along.
 */
function buildChunks(lines: string[], minMergeChars = 140, maxChunkChars = 900): Chunk[] {
  const chunks: Chunk[] = [];
  let currentHeading: string | null = null;
  let bufLines: string[] = [];
  let bufStart = 1;
  let bufChars = 0;
  let bufHasHeadingOnly = false;
  let inDefinition = false;
  let activeFence: string | null = null;

  const flush = (endLine: number) => {
    if (bufLines.length === 0) return;
    let end = endLine;
    while (bufLines.length > 0 && bufLines[bufLines.length - 1]?.trim() === "") {
      bufLines.pop();
      end -= 1;
    }
    const text = bufLines.join("\n").trim();
    if (text.length > 0) {
      chunks.push({
        startLine: bufStart,
        endLine: Math.max(bufStart, end),
        heading: currentHeading,
        text,
        tokens: tokenize(`${currentHeading ?? ""} ${text}`),
      });
    }
    bufLines = [];
    bufChars = 0;
    bufHasHeadingOnly = false;
    inDefinition = false;
  };

  for (let i = 0; i < lines.length; i++) {
    const lineNo = i + 1;
    const line = lines[i] ?? "";
    const trimmed = line.trim();

    // Track fenced code blocks so we never split inside a code block
    const fenceMatch = trimmed.match(/^(`{3,}|~{3,})/);
    if (fenceMatch) {
      if (!activeFence) {
        // Start of code fence: keep short lead-in/definition attached, otherwise start cleanly if large
        if (bufChars >= maxChunkChars * 0.7 && !bufHasHeadingOnly) {
          flush(lineNo - 1);
          bufStart = lineNo;
        }
        if (bufLines.length === 0) bufStart = lineNo;
        activeFence = fenceMatch[1][0].repeat(fenceMatch[1].length);
        bufLines.push(line);
        bufChars += line.length + 1;
        bufHasHeadingOnly = false;
        continue;
      } else if (trimmed.startsWith(activeFence[0].repeat(activeFence.length)) && trimmed.replace(/[`~]/g, "") === "") {
        bufLines.push(line);
        bufChars += line.length + 1;
        activeFence = null;
        continue;
      }
    }

    if (activeFence) {
      bufLines.push(line);
      bufChars += line.length + 1;
      continue;
    }

    const headingMatch = line.match(/^(#{1,6})\s+(.+)$/);
    if (headingMatch) {
      flush(lineNo - 1);
      currentHeading = headingMatch[2].trim();
      bufStart = lineNo;
      bufLines.push(line);
      bufChars = line.length;
      bufHasHeadingOnly = true;
      continue;
    }

    // Start a fresh chunk at a new definition term (`**term**` followed by `: ...`)
    const nextLine = lines[i + 1] ?? "";
    const isDefinitionStart = /^\*\*[^*]+\*\*$/.test(trimmed) && nextLine.startsWith(": ");
    if (isDefinitionStart) {
      if (bufLines.length > 0 && !bufHasHeadingOnly) {
        flush(lineNo - 1);
      }
      if (bufLines.length === 0) bufStart = lineNo;
      bufLines.push(line);
      bufChars += line.length + 1;
      bufHasHeadingOnly = true;
      inDefinition = true;
      continue;
    }

    const isBlank = trimmed === "";
    if (isBlank) {
      // Keep multi-paragraph definition bodies (`: ...` followed by blank line + indented `  ...`) atomic
      if (inDefinition && (nextLine.startsWith("  ") || nextLine.startsWith(": "))) {
        bufLines.push("");
        bufChars += 1;
        continue;
      }
      if (!bufHasHeadingOnly && bufChars >= minMergeChars) {
        flush(lineNo - 1);
      } else if (bufLines.length > 0) {
        bufLines.push("");
        bufChars += 1;
        inDefinition = false;
      }
      continue;
    }

    if (inDefinition && !line.startsWith(": ") && !line.startsWith("  ")) {
      inDefinition = false;
    }

    if (bufLines.length === 0) {
      bufStart = lineNo;
    }

    if (bufChars + line.length + 1 > maxChunkChars && bufLines.length > 0 && !line.startsWith(": ") && !line.startsWith("  ")) {
      flush(lineNo - 1);
      bufStart = lineNo;
    }

    bufLines.push(line);
    bufChars += line.length + 1;
    bufHasHeadingOnly = false;
  }

  flush(lines.length);
  return chunks;
}

export function formatPassageHeader(p: Pick<RankedPassage, "start_line" | "end_line" | "heading" | "score">): string {
  const heading = p.heading ? ` — ${p.heading}` : "";
  return `[L${p.start_line}-L${p.end_line}${heading} | score=${p.score}]`;
}

/**
 * Selects the most relevant passages for `query` using Okapi BM25.
 * Strictly enforces `maxChars` INCLUDING formatted headers and separators so callers
 * never exceed their declared character budget.
 */
export function extractRelevantPassages(
  lines: string[],
  query: string,
  maxChars: number,
  maxPassages = 6,
): { passages: RankedPassage[]; formatted: string; total_chunks: number; truncated: boolean } {
  const chunks = buildChunks(lines);
  if (chunks.length === 0) {
    return { passages: [], formatted: "", total_chunks: 0, truncated: false };
  }

  const queryTerms = Array.from(new Set(tokenize(query)));
  const N = chunks.length;
  const avgDocLen = chunks.reduce((sum, c) => sum + c.tokens.length, 0) / Math.max(1, N);

  const df = new Map<string, number>();
  for (const term of queryTerms) {
    let count = 0;
    for (const chunk of chunks) {
      if (chunk.tokens.includes(term)) count += 1;
    }
    df.set(term, count);
  }

  const k1 = 1.5;
  const b = 0.75;
  const lowerQuery = query.trim().toLowerCase();

  const scored = chunks.map((chunk, idx) => {
    const tf = new Map<string, number>();
    for (const t of chunk.tokens) {
      tf.set(t, (tf.get(t) ?? 0) + 1);
    }

    const docLen = Math.max(1, chunk.tokens.length);
    let bm25Score = 0;
    let matchedDistinctTerms = 0;

    for (const term of queryTerms) {
      const freq = tf.get(term) ?? 0;
      if (freq === 0) continue;
      matchedDistinctTerms += 1;
      const docFreq = df.get(term) ?? 0;
      const idf = Math.log(1 + (N - docFreq + 0.5) / (docFreq + 0.5));
      const denom = freq + k1 * (1 - b + (b * docLen) / Math.max(1, avgDocLen));
      bm25Score += idf * ((freq * (k1 + 1)) / denom);
    }

    const hasExactPhrase = lowerQuery.length >= 4 && chunk.text.toLowerCase().includes(lowerQuery);
    if (hasExactPhrase) {
      bm25Score += 2.5;
    }
    if (queryTerms.length > 1 && matchedDistinctTerms > 0) {
      bm25Score *= 0.65 + 0.35 * (matchedDistinctTerms / queryTerms.length);
    }

    return {
      chunk,
      matched: matchedDistinctTerms > 0 || hasExactPhrase,
      score: bm25Score > 0 ? bm25Score + 0.001 / (idx + 1) : 0,
    };
  });

  // Only keep chunks that actually matched at least one term (unless nothing matched at all)
  const matching = scored.filter((s) => s.matched);
  const pool = matching.length > 0 ? matching : scored.slice(0, 1);
  pool.sort((a, b) => b.score - a.score);

  const topScore = pool[0]?.score ?? 0;
  // Drop ultra-weak filler chunks when we already have a strong top hit (saves context!)
  const filteredPool =
    topScore >= 2.0
      ? pool.filter((item, idx) => idx === 0 || item.score >= topScore * 0.15)
      : pool;

  const separator = "\n\n---\n\n";
  const selected: RankedPassage[] = [];
  let usedFormattedChars = 0;
  let truncated = false;

  for (const item of filteredPool) {
    if (selected.length >= maxPassages) {
      truncated = true;
      break;
    }

    const roundedScore = Math.round(item.score * 100) / 100;
    const header = formatPassageHeader({
      start_line: item.chunk.startLine,
      end_line: item.chunk.endLine,
      heading: item.chunk.heading,
      score: roundedScore,
    });
    const sepCost = selected.length > 0 ? separator.length : 0;
    const overhead = sepCost + header.length + 1; // +1 for newline between header & body
    const availableForBody = maxChars - usedFormattedChars - overhead;

    if (availableForBody < 80) {
      truncated = true;
      break;
    }

    let text = item.chunk.text;
    if (text.length > availableForBody) {
      text = trimOnWordBoundary(text, availableForBody);
      truncated = true;
    }

    selected.push({
      start_line: item.chunk.startLine,
      end_line: item.chunk.endLine,
      heading: item.chunk.heading,
      score: roundedScore,
      text,
    });
    usedFormattedChars += overhead + text.length;
  }

  // Re-order selected passages in document reading order
  selected.sort((a, b) => a.start_line - b.start_line);

  const formatted = selected
    .map((p) => `${formatPassageHeader(p)}\n${p.text}`)
    .join(separator);

  return {
    passages: selected,
    formatted,
    total_chunks: chunks.length,
    truncated: truncated || selected.length < chunks.length,
  };
}
