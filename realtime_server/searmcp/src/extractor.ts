import { Readability } from "@mozilla/readability";
import { JSDOM, VirtualConsole } from "jsdom";
import TurndownService from "turndown";
// @ts-expect-error turndown-plugin-gfm has no bundled TypeScript declarations
import { gfm } from "turndown-plugin-gfm";
import { extractText as extractPdfText } from "unpdf";
import { cleanUrl } from "./url.js";

export interface DocumentOutlineItem {
  level: number;
  text: string;
  line: number;
}

export interface DocumentLink {
  id: number;
  text: string;
  url: string;
}

export interface ExtractedDocumentContent {
  title: string;
  published_date: string | null;
  updated_date: string | null;
  extractor: "readability" | "html-fallback" | "pdf" | "plain" | "json";
  lines: string[];
  raw_lines: string[];
  outline: DocumentOutlineItem[];
  outline_truncated: boolean;
  links: DocumentLink[];
  total_chars: number;
}

function createSilentDom(html: string, url: string): JSDOM {
  const virtualConsole = new VirtualConsole();
  // Suppress noisy JSDOM CSS/script parse warnings on wild web HTML
  virtualConsole.on("jsdomError", () => {});
  return new JSDOM(html, { url, virtualConsole });
}

function normalizeWhitespaceLines(text: string): string[] {
  const normalized = text
    .replace(/\r\n/g, "\n")
    .replace(/\r/g, "\n")
    .replace(/[ \t]+\n/g, "\n")
    .replace(/\n{3,}/g, "\n\n")
    .trim();
  if (!normalized) return [];
  return normalized.split("\n");
}

function extractOutline(
  lines: string[],
  maxItems = 60,
): { items: DocumentOutlineItem[]; truncated: boolean } {
  const items: DocumentOutlineItem[] = [];
  let truncated = false;
  for (let i = 0; i < lines.length; i++) {
    const match = lines[i]?.match(/^(#{1,6})\s+(.+?)\s*#*$/);
    if (match) {
      const text = match[2].replace(/\[([^\]]+)\]\[\d+\]/g, "$1").trim();
      if (text) {
        if (items.length >= maxItems) {
          truncated = true;
          break;
        }
        items.push({
          level: match[1].length,
          text: text.length > 120 ? `${text.slice(0, 117)}…` : text,
          line: i + 1,
        });
      }
    }
  }
  return { items, truncated };
}

function parseIsoDate(val: string | null | undefined): string | null {
  if (!val) return null;
  const parsed = Date.parse(val.trim());
  if (!Number.isFinite(parsed)) return null;
  return new Date(parsed).toISOString().slice(0, 10);
}

function extractDocumentDates(doc: Document): {
  published_date: string | null;
  updated_date: string | null;
} {
  let published: string | null = null;
  let updated: string | null = null;

  const publishedSelectors = [
    'meta[property="article:published_time"]',
    'meta[name="pubdate"]',
    'meta[name="publishdate"]',
    'meta[name="date"]',
    'meta[name="DC.date.issued"]',
  ];
  for (const sel of publishedSelectors) {
    const d = parseIsoDate(doc.querySelector(sel)?.getAttribute("content"));
    if (d) {
      published = d;
      break;
    }
  }

  const updatedSelectors = [
    'meta[property="article:modified_time"]',
    'meta[property="og:updated_time"]',
    'meta[name="last-modified"]',
  ];
  for (const sel of updatedSelectors) {
    const d = parseIsoDate(doc.querySelector(sel)?.getAttribute("content"));
    if (d) {
      updated = d;
      break;
    }
  }

  // Inspect JSON-LD if present
  if (!published || !updated) {
    for (const script of doc.querySelectorAll('script[type="application/ld+json"]')) {
      try {
        const json = JSON.parse(script.textContent || "") as Record<string, unknown>;
        if (!published && typeof json.datePublished === "string") {
          published = parseIsoDate(json.datePublished);
        }
        if (!updated && typeof json.dateModified === "string") {
          updated = parseIsoDate(json.dateModified);
        }
      } catch {
        // ignore malformed JSON-LD
      }
    }
  }

  // Check <time datetime>: classify by nearby text ("revised"/"updated"/"modified" -> updated_date)
  if (!published || !updated) {
    const timeEl = doc.querySelector("time[datetime]");
    const d = parseIsoDate(timeEl?.getAttribute("datetime"));
    if (d) {
      const ctx = (timeEl?.parentElement?.textContent || "").toLowerCase();
      if (/\b(revised|updated|modified|aktualisiert|geändert)\b/.test(ctx)) {
        updated ??= d;
      } else {
        published ??= d;
      }
    }
  }

  return { published_date: published, updated_date: updated };
}

function extractBestTitle(doc: Document, readabilityTitle: string | null | undefined, url: string): string {
  const candidates = [
    readabilityTitle,
    doc.querySelector('meta[property="og:title"]')?.getAttribute("content"),
    doc.querySelector("title")?.textContent,
    doc.querySelector("h1")?.textContent,
  ];
  for (const c of candidates) {
    const clean = (c || "").replace(/\s+/g, " ").trim();
    if (clean.length > 0 && clean.length <= 200) {
      return clean;
    }
  }
  try {
    return new URL(url).hostname;
  } catch {
    return url;
  }
}

function htmlToCompactMarkdown(
  htmlFragment: string,
  baseUrl: string,
): { markdown: string; links: DocumentLink[] } {
  const links: DocumentLink[] = [];
  const urlToId = new Map<string, number>();

  const registerLink = (href: string, label: string): number | null => {
    try {
      const resolved = new URL(href, baseUrl);
      if (resolved.protocol !== "http:" && resolved.protocol !== "https:") return null;
      const cleaned = cleanUrl(resolved.toString());
      const existing = urlToId.get(cleaned);
      if (existing !== undefined) return existing;
      if (links.length >= 200) return null;
      const id = links.length + 1;
      urlToId.set(cleaned, id);
      links.push({
        id,
        text: label.replace(/\s+/g, " ").trim().slice(0, 100) || cleaned,
        url: cleaned,
      });
      return id;
    } catch {
      return null;
    }
  };

  const turndown = new TurndownService({
    headingStyle: "atx",
    codeBlockStyle: "fenced",
    bulletListMarker: "-",
    emDelimiter: "*",
  });
  turndown.use(gfm);
  // Keep intraword underscores unescaped (GFM doesn't italicize foo_bar, and escaping breaks web_find on snake_case identifiers)
  const defaultEscape = turndown.escape.bind(turndown);
  turndown.escape = (str: string) =>
    defaultEscape(str).replace(/([A-Za-z0-9])\\_([A-Za-z0-9])/g, "$1_$2").replace(/([A-Za-z0-9])\\_([A-Za-z0-9])/g, "$1_$2");

  // Drop non-content noise tags and Sphinx permalink anchors (¶) completely
  turndown.remove(["script", "style", "noscript", "iframe", "canvas", "form", "button"]);
  turndown.remove((node) => {
    const tag = node.nodeName.toLowerCase();
    if (tag === "svg") return true;
    if (tag === "a" && (node as Element).classList?.contains("headerlink")) return true;
    return false;
  });

  // Preserve ALL <pre> blocks verbatim as fenced code blocks (including Sphinx/Pygments <pre> without <code>)
  turndown.addRule("verbatimPreCodeBlocks", {
    filter: (node) => node.nodeName === "PRE",
    replacement: (_content, node) => {
      const pre = node as HTMLElement;
      const codeEl = pre.querySelector("code");
      const rawCode = (codeEl ? codeEl.textContent : pre.textContent) ?? "";
      const cleanedCode = rawCode.replace(/\r\n/g, "\n").replace(/^\n+|\n+$/g, "");
      if (!cleanedCode) return "";

      // Detect language from <code>, <pre>, or parent Sphinx .highlight-<lang> wrapper
      const classSources = [
        codeEl?.getAttribute("class") || "",
        pre.getAttribute("class") || "",
        pre.parentElement?.getAttribute("class") || "",
        pre.parentElement?.parentElement?.getAttribute("class") || "",
      ].join(" ");
      const langMatch = classSources.match(/\b(?:language-|lang-|highlight-)([a-z0-9_+-]+)\b/i);
      const lang =
        langMatch && !["default", "none", "text", "plain"].includes(langMatch[1].toLowerCase())
          ? langMatch[1].toLowerCase()
          : "";

      // Pick fence longer than any backtick run inside the code
      const longestTicks = Math.max(2, ...(cleanedCode.match(/`+/g) || []).map((m) => m.length));
      const fence = "`".repeat(longestTicks + 1);
      return `\n\n${fence}${lang}\n${cleanedCode}\n${fence}\n\n`;
    },
  });

  // Keep definition list terms (<dt>) tightly bound to their definitions (<dd>) without blank-line splits
  turndown.addRule("compactDefinitionTerm", {
    filter: "dt",
    replacement: (content) => {
      // Ensure space between adjacent inline code & classifier spans like "`q`required" -> "`q` required"
      const term = content
        .replace(/(`[^`]+`)([A-Za-z0-9(])/g, "$1 $2")
        .replace(/\s+/g, " ")
        .trim();
      return term ? `\n\n**${term}**\n` : "";
    },
  });
  turndown.addRule("compactDefinitionDesc", {
    filter: "dd",
    replacement: (content) => {
      const desc = content.trim().replace(/\n{3,}/g, "\n\n");
      return desc ? `: ${desc.replace(/\n/g, "\n  ")}\n` : "";
    },
  });

  // Replace verbose inline URLs with compact numbered references: `[Label][1]`
  // Saves 20-40% tokens on link-heavy docs while enabling `web_fetch(doc_id, link_id)`.
  turndown.addRule("compactNumberedLinks", {
    filter: (node) => node.nodeName === "A" && Boolean((node as HTMLAnchorElement).getAttribute("href")),
    replacement: (content, node) => {
      const anchor = node as HTMLAnchorElement;
      const href = anchor.getAttribute("href") || "";
      const label = content.replace(/\s+/g, " ").trim();
      if (!label) return "";
      const id = registerLink(href, label);
      if (id === null) return label;
      return `[${label}][${id}]`;
    },
  });

  // Replace images with concise alt text only (avoid dumping huge data: URIs or CDN paths)
  turndown.addRule("compactImages", {
    filter: "img",
    replacement: (_content, node) => {
      const alt = ((node as HTMLImageElement).getAttribute("alt") || "").trim();
      return alt ? `[img: ${alt.slice(0, 80)}]` : "";
    },
  });

  const markdown = turndown.turndown(htmlFragment);
  return { markdown, links };
}

export async function extractDocumentContent(
  buffer: Buffer,
  contentType: string,
  finalUrl: string,
): Promise<ExtractedDocumentContent> {
  const mime = contentType.split(";")[0]?.trim().toLowerCase() || "application/octet-stream";

  // 1. PDF extraction
  if (mime === "application/pdf" || finalUrl.toLowerCase().endsWith(".pdf")) {
    const result = await extractPdfText(new Uint8Array(buffer), { mergePages: false });
    const pages = Array.isArray(result.text) ? result.text : [String(result.text ?? "")];
    const parts: string[] = [];
    for (let i = 0; i < pages.length; i++) {
      const pageText = (pages[i] || "").replace(/[ \t]+/g, " ").trim();
      parts.push(`## Page ${i + 1} / ${result.totalPages}`);
      if (pageText) parts.push(pageText);
    }
    const lines = normalizeWhitespaceLines(parts.join("\n\n"));
    const title = (() => {
      try {
        const seg = new URL(finalUrl).pathname.split("/").filter(Boolean).pop();
        return seg ? decodeURIComponent(seg) : finalUrl;
      } catch {
        return finalUrl;
      }
    })();

    const pdfOutline = extractOutline(lines);
    return {
      title,
      published_date: null,
      updated_date: null,
      extractor: "pdf",
      lines,
      raw_lines: lines,
      outline: pdfOutline.items,
      outline_truncated: pdfOutline.truncated,
      links: [],
      total_chars: lines.join("\n").length,
    };
  }

  const rawText = buffer.toString("utf-8");

  // 2. JSON responses
  if (mime === "application/json" || mime.endsWith("+json")) {
    let pretty = rawText;
    try {
      pretty = JSON.stringify(JSON.parse(rawText), null, 2);
    } catch {
      // keep rawText
    }
    const lines = normalizeWhitespaceLines(pretty);
    return {
      title: finalUrl,
      published_date: null,
      updated_date: null,
      extractor: "json",
      lines,
      raw_lines: normalizeWhitespaceLines(rawText),
      outline: [],
      outline_truncated: false,
      links: [],
      total_chars: lines.join("\n").length,
    };
  }

  // 3. Plain text / Markdown / XML / Code
  if (
    mime.startsWith("text/") &&
    mime !== "text/html" &&
    mime !== "application/xhtml+xml"
  ) {
    const lines = normalizeWhitespaceLines(rawText);
    const firstHeading = lines.find((l) => /^#\s+/.test(l))?.replace(/^#\s+/, "").trim();
    const plainOutline = extractOutline(lines);
    return {
      title: firstHeading || finalUrl,
      published_date: null,
      updated_date: null,
      extractor: "plain",
      lines,
      raw_lines: lines,
      outline: plainOutline.items,
      outline_truncated: plainOutline.truncated,
      links: [],
      total_chars: lines.join("\n").length,
    };
  }

  // 4. HTML extraction via Mozilla Readability + fallback
  // Cap HTML passed into JSDOM to keep memory & CPU predictable
  const cappedHtml = rawText.length > 2_000_000 ? rawText.slice(0, 2_000_000) : rawText;
  const dom = createSilentDom(cappedHtml, finalUrl);

  try {
    const doc = dom.window.document;
    const { published_date, updated_date } = extractDocumentDates(doc);

    // Clone for Readability since Readability mutates the DOM in-place
    const readabilityDom = createSilentDom(cappedHtml, finalUrl);
    let article: ReturnType<Readability["parse"]> = null;
    try {
      const reader = new Readability(readabilityDom.window.document, {
        charThreshold: 120,
        keepClasses: true,
      });
      article = reader.parse();
    } catch {
      article = null;
    } finally {
      readabilityDom.window.close();
    }

    const title = extractBestTitle(doc, article?.title, finalUrl);

    // Prepare cleaned semantic <article>/<main> fallback (and detect when Readability drops API <dl> docs)
    const semanticRoot =
      doc.querySelector("article") ??
      doc.querySelector("main") ??
      doc.querySelector("[role='main']");
    let semanticFallbackHtml = "";
    let semanticFallbackTextLen = 0;
    let semanticHasDl = false;

    if (semanticRoot) {
      const clone = semanticRoot.cloneNode(true) as Element;
      for (const sel of [
        "script",
        "style",
        "noscript",
        "nav",
        "header",
        "footer",
        "aside",
        "[role='navigation']",
        "[role='banner']",
        "[role='contentinfo']",
        ".cookie-banner",
        "#cookie-banner",
        ".headerlink",
      ]) {
        for (const el of clone.querySelectorAll(sel)) {
          el.remove();
        }
      }
      semanticFallbackHtml = clone.innerHTML;
      semanticFallbackTextLen = (clone.textContent || "").replace(/\s+/g, " ").trim().length;
      semanticHasDl = clone.querySelector("dl") !== null;
    }

    const readabilityTextLen = (article?.textContent || "").replace(/\s+/g, " ").trim().length;
    const readabilityDroppedDl =
      semanticHasDl &&
      Boolean(article?.content) &&
      !article!.content!.includes("<dl") &&
      semanticFallbackTextLen > readabilityTextLen * 1.2;

    let htmlFragment = "";
    let extractor: "readability" | "html-fallback" = "readability";

    if (article?.content && readabilityTextLen >= 80 && !readabilityDroppedDl) {
      htmlFragment = article.content;
    } else if (semanticFallbackHtml && semanticFallbackTextLen >= 80) {
      extractor = "html-fallback";
      htmlFragment = semanticFallbackHtml;
    } else {
      extractor = "html-fallback";
      for (const sel of [
        "script",
        "style",
        "noscript",
        "nav",
        "header",
        "footer",
        "aside",
        "[role='navigation']",
        "[role='banner']",
        "[role='contentinfo']",
        ".cookie-banner",
        "#cookie-banner",
      ]) {
        for (const el of doc.querySelectorAll(sel)) {
          el.remove();
        }
      }
      htmlFragment = doc.body?.innerHTML || "";
    }

    const { markdown, links } = htmlToCompactMarkdown(htmlFragment, finalUrl);
    const lines = normalizeWhitespaceLines(markdown);
    const rawLines = normalizeWhitespaceLines(rawText);

    const htmlOutline = extractOutline(lines);
    return {
      title,
      published_date,
      updated_date,
      extractor,
      lines,
      raw_lines: rawLines,
      outline: htmlOutline.items,
      outline_truncated: htmlOutline.truncated,
      links,
      total_chars: lines.join("\n").length,
    };
  } finally {
    dom.window.close();
  }
}
