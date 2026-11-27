#include "ParsedText.h"

#include <BidiUtils.h>
#include <ComplexShaper.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <TextScan.h>
#include <ThaiCharClass.h>
#include <ThaiCluster.h>
#include <ThaiSegmenter.h>
#include <Utf8.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <string_view>
#include <vector>

#include "CjkBreaks.h"
#include "TokenBoundary.h"
#include "hyphenation/HyphenationCommon.h"
#include "hyphenation/Hyphenator.h"

constexpr int MAX_COST = std::numeric_limits<int>::max();
#ifdef THAI_RENDER_PROBE
uint8_t ParsedText::probeThaiSpaceWeight = 4;
#endif

namespace {

// Soft hyphen byte pattern used throughout EPUBs (UTF-8 for U+00AD).
constexpr char SOFT_HYPHEN_UTF8[] = "\xC2\xAD";
constexpr size_t SOFT_HYPHEN_BYTES = 2;
// Paragraph-level direction: scan the first N words to find base direction.
constexpr size_t RTL_PARAGRAPH_PROBE_WORDS = 3;
// Per-word: scan enough chars to see through leading neutrals (quotes, numbers)
// before giving up. 64 is a hedge for pathological cases like long numeric tokens.
constexpr int RTL_PER_WORD_PROBE_DEPTH = 64;
constexpr size_t MIN_JUSTIFY_GAPS = 1;

// Returns the first rendered codepoint of a word (skipping leading soft hyphens).
uint32_t firstCodepoint(const std::string_view word) {
  const auto* ptr = reinterpret_cast<const unsigned char*>(word.data());
  const auto* const end = ptr + word.size();
  while (ptr < end) {
    const uint32_t cp = utf8NextCodepoint(&ptr);
    if (cp == 0) return 0;
    if (cp != 0x00AD) return cp;  // skip soft hyphens
  }
  return 0;
}

// Returns the last codepoint of a word by scanning backward for the start of the last UTF-8 sequence.
uint32_t lastCodepoint(const std::string_view word) {
  if (word.empty()) return 0;
  // UTF-8 continuation bytes start with 10xxxxxx; scan backward to find the leading byte.
  size_t i = word.size() - 1;
  while (i > 0 && (static_cast<uint8_t>(word[i]) & 0xC0) == 0x80) {
    --i;
  }
  const auto* ptr = reinterpret_cast<const unsigned char*>(word.data() + i);
  return utf8NextCodepoint(&ptr);
}

bool containsSoftHyphen(const std::string_view word) { return word.find(SOFT_HYPHEN_UTF8) != std::string_view::npos; }

bool containsCjkBreakableCodepoint(const std::string& text) {
  const auto* ptr = reinterpret_cast<const unsigned char*>(text.c_str());
  while (*ptr) {
    const uint32_t cp = utf8NextCodepoint(&ptr);
    if (utf8IsCjkBreakable(cp)) {
      return true;
    }
  }
  return false;
}

uint32_t countCodepoints(const std::string_view text) {
  const auto* ptr = reinterpret_cast<const unsigned char*>(text.data());
  const auto* const end = ptr + text.size();
  uint32_t count = 0;
  while (ptr < end) {
    utf8NextCodepoint(&ptr);
    count++;
  }
  return count;
}

// Line-end split points inside a Hangul word, using the CJK boundary rules (no hyphen is drawn).
std::vector<Hyphenator::BreakInfo> hangulLineEndBreaks(const std::string& word) {
  std::vector<Hyphenator::BreakInfo> breaks;
  if (word.empty()) return breaks;
  const auto* const start = reinterpret_cast<const unsigned char*>(word.c_str());
  const auto* ptr = start;
  uint32_t prev = utf8NextCodepoint(&ptr);
  while (*ptr) {
    const size_t offset = static_cast<size_t>(ptr - start);
    const uint32_t cur = utf8NextCodepoint(&ptr);
    if ((utf8IsHangul(prev) || utf8IsHangul(cur)) && CjkBreaks::boundaryAllowsBreak(prev, cur)) {
      breaks.push_back({offset, false});
    }
    prev = cur;
  }
  return breaks;
}

// Scans text for explicit hyphens or dashes and returns byte offsets where a line break is permitted right after
// the hyphen/dash. Multi-character hyphen/dash runs are kept together as an indivisible unit.
std::vector<size_t> explicitHyphenBreakByteOffsets(const std::string& text, const bool attachToPrevious) {
  std::vector<size_t> breakOffsets;
  const auto* ptr = reinterpret_cast<const unsigned char*>(text.c_str());
  const auto* const start = ptr;
  const auto* const end = ptr + text.size();

  bool hasLeadingContent = attachToPrevious;

  while (ptr < end) {
    const uint32_t cp = utf8NextCodepoint(&ptr);
    if (cp == 0) break;

    if (TokenBoundary::allowsBreakAfterExplicitHyphen(cp)) {
      while (ptr < end) {
        const auto* const nextStart = ptr;
        const uint32_t nextCp = utf8NextCodepoint(&ptr);
        if (!TokenBoundary::allowsBreakAfterExplicitHyphen(nextCp)) {
          ptr = nextStart;
          break;
        }
      }

      if (hasLeadingContent && ptr < end) {
        breakOffsets.push_back(static_cast<size_t>(ptr - start));
      }
      hasLeadingContent = true;
    } else {
      hasLeadingContent = true;
    }
  }

  return breakOffsets;
}

int computeJustifyExtra(const int spareSpace, const size_t gapCount) {
  if (gapCount < MIN_JUSTIFY_GAPS || spareSpace <= 0) return 0;
  // Distribute the spare space evenly across gaps. Do NOT bail out to 0 when the
  // per-gap stretch is large: a sparse line (few words on a wide page) legitimately
  // needs big gaps to reach the margin. Returning 0 there disables justification for
  // that line, leaving it right-aligned (RTL) / left-aligned (LTR) — the mismatched
  // alignment bug. Match the un-capped behavior of the old code.
  return spareSpace / static_cast<int>(gapCount);
}

// Removes every soft hyphen in-place so rendered glyphs match measured widths.
void stripSoftHyphensInPlace(std::string& word) {
  size_t pos = 0;
  while ((pos = word.find(SOFT_HYPHEN_UTF8, pos)) != std::string::npos) {
    word.erase(pos, SOFT_HYPHEN_BYTES);
  }
}

constexpr int scaleSpace(const int advance, const uint8_t wordSpacingPercent) {
  return wordSpacingPercent == 100 ? advance : (advance * wordSpacingPercent + 50) / 100;
}

// Returns the advance width for a word while ignoring soft hyphen glyphs and optionally appending a visible hyphen.
// Uses advance width (sum of glyph advances + kerning) rather than bounding box width so that italic glyph overhangs
// don't inflate inter-word spacing.
// `word` is usually NUL-terminated at data()[size()] (arena entries and
// std::string arguments), but focus-split candidates pass PREFIX views of a
// stored word. Probing data()[size()] is in-bounds for every caller (it is
// either the word's own NUL or a mid-word byte of the same arena entry) and
// routes unterminated views through the copying path so the C API never
// measures past the view.
uint16_t measureWordWidth(const GfxRenderer& renderer, const int fontId, const std::string_view word,
                          const EpdFontFamily::Style style, const int8_t characterSpacing,
                          const uint8_t wordSpacingPercent, const bool renderedMetrics,
                          const bool appendHyphen = false) {
  if (word.size() == 1 && word[0] == ' ' && !appendHyphen) {
    return scaleSpace(renderer.getSpaceWidth(fontId, style), wordSpacingPercent);
  }
  const bool hasSoftHyphen = containsSoftHyphen(word);
  if (!hasSoftHyphen && !appendHyphen && word.data()[word.size()] == '\0') {
    return renderer.getTextAdvanceX(
        fontId, word.data(), style, characterSpacing, BidiUtils::BidiBaseDir::AUTO,
        renderedMetrics ? GfxRenderer::TextMeasureMode::Rendered : GfxRenderer::TextMeasureMode::Layout);
  }

  std::string sanitized(word);
  if (hasSoftHyphen) {
    stripSoftHyphensInPlace(sanitized);
  }
  if (appendHyphen) {
    sanitized.push_back('-');
  }
  return renderer.getTextAdvanceX(
      fontId, sanitized.c_str(), style, characterSpacing, BidiUtils::BidiBaseDir::AUTO,
      renderedMetrics ? GfxRenderer::TextMeasureMode::Rendered : GfxRenderer::TextMeasureMode::Layout);
}

// True when a token ends with a hyphen or dash that allows a line break after it. U+00AD is
// excluded because it renders as nothing, so only a hyphenation break -- which substitutes a
// visible '-' -- may use it; U+2011 because forbidding that break is its purpose.
bool endsWithBreakableHyphen(const std::string_view token) {
  if (token.empty()) return false;
  return TokenBoundary::allowsBreakAfterExplicitHyphen(lastCodepoint(token));
}

// Focus Reading renders the first `focusBoundary` bytes of a token bold and the rest at the
// token's own style; 0 means no emphasis. The bold run is at most 9 codepoints (see addWord),
// so it is copied to a stack buffer rather than a substring: this runs once per word during
// pagination and must not allocate.
constexpr size_t FOCUS_PREFIX_BUF_SIZE = 40;

// Bold prefix width plus kerning across the weight change. In LTR this is also
// the offset to the regular suffix; in RTL it contributes to the total word width.
uint16_t measureFocusPrefixAdvance(const GfxRenderer& renderer, const int fontId, const std::string_view word,
                                   const EpdFontFamily::Style style, const uint8_t focusBoundary,
                                   const int8_t characterSpacing, const bool renderedMetrics) {
  char prefixBuf[FOCUS_PREFIX_BUF_SIZE];
  const size_t prefixLen = std::min<size_t>(focusBoundary, FOCUS_PREFIX_BUF_SIZE - 1);
  memcpy(prefixBuf, word.data(), prefixLen);
  prefixBuf[prefixLen] = '\0';

  const auto boldStyle = static_cast<EpdFontFamily::Style>(style | EpdFontFamily::BOLD);
  const auto* suffixPtr = reinterpret_cast<const unsigned char*>(word.data() + focusBoundary);
  const uint32_t suffixFirst = utf8NextCodepoint(&suffixPtr);
  const bool rtl = BidiUtils::startsWithRtl(prefixBuf);
  const int kerning =
      rtl ? renderer.getKerning(fontId, suffixFirst, lastCodepoint(prefixBuf), style, characterSpacing)
          : renderer.getKerning(fontId, lastCodepoint(prefixBuf), suffixFirst, boldStyle, characterSpacing);
  return static_cast<uint16_t>(renderer.getTextAdvanceX(fontId, prefixBuf, boldStyle, characterSpacing,
                                                        BidiUtils::BidiBaseDir::AUTO,
                                                        renderedMetrics ? GfxRenderer::TextMeasureMode::Rendered
                                                                        : GfxRenderer::TextMeasureMode::Layout) +
                               kerning);
}

// Advance width of a whole token, accounting for a bold focus prefix when it has one.
uint16_t measureFocusWordWidth(const GfxRenderer& renderer, const int fontId, const std::string_view word,
                               const EpdFontFamily::Style style, const uint8_t focusBoundary,
                               const int8_t characterSpacing, const uint8_t wordSpacingPercent,
                               const bool renderedMetrics, const bool appendHyphen = false) {
  if (focusBoundary == 0) {
    return measureWordWidth(renderer, fontId, word, style, characterSpacing, wordSpacingPercent, renderedMetrics,
                            appendHyphen);
  }
  if (focusBoundary >= word.size()) {
    // The bold run covers the whole token, as for a split candidate ending on the boundary.
    return measureWordWidth(renderer, fontId, word, static_cast<EpdFontFamily::Style>(style | EpdFontFamily::BOLD),
                            characterSpacing, wordSpacingPercent, renderedMetrics, appendHyphen);
  }
  // Through measureWordWidth (not getTextAdvanceX directly): `word` itself can
  // be an unterminated prefix view here, and the suffix view inherits that.
  const uint16_t suffixWidth = measureWordWidth(renderer, fontId, word.substr(focusBoundary), style, characterSpacing,
                                                wordSpacingPercent, renderedMetrics, appendHyphen);
  return measureFocusPrefixAdvance(renderer, fontId, word, style, focusBoundary, characterSpacing, renderedMetrics) +
         suffixWidth;
}

// The renderer's C API needs a terminator for a non-owning prefix. Production
// dictionary-sized tokens use bounded scratch. The legacy mode measures larger
// prefixes cluster-by-cluster; exact metrics must preserve the complete native run.
uint16_t measureThaiPrefix(const GfxRenderer& renderer, const int fontId, const std::string_view prefix,
                           const EpdFontFamily::Style style, const uint8_t focusBoundary, const int8_t tracking,
                           const uint8_t spacing, const bool renderedMetrics, char* exactPrefixScratch) {
  char terminated[thai::MAX_DICTIONARY_WORD_CODEPOINTS * 3 + 1];
  if (prefix.size() < sizeof(terminated)) {
    memcpy(terminated, prefix.data(), prefix.size());
    terminated[prefix.size()] = '\0';
    return measureFocusWordWidth(renderer, fontId, std::string_view(terminated, prefix.size()), style, focusBoundary,
                                 tracking, spacing, renderedMetrics);
  }
  if (renderedMetrics) {
    const char saved = exactPrefixScratch[prefix.size()];
    exactPrefixScratch[prefix.size()] = '\0';
    const auto width = measureFocusWordWidth(renderer, fontId, std::string_view(exactPrefixScratch, prefix.size()),
                                             style, focusBoundary, tracking, spacing, true);
    exactPrefixScratch[prefix.size()] = saved;
    return width;
  }
  size_t offset = 0;
  thai::Cluster cluster{};
  int width = 0;
  uint32_t previous = 0;
  auto previousStyle = style;
  while (thai::nextCluster(prefix, offset, cluster, true)) {
    const auto part = prefix.substr(cluster.begin, cluster.end - cluster.begin);
    if (!cluster.valid || part.size() >= sizeof(terminated)) return std::numeric_limits<uint16_t>::max();
    memcpy(terminated, part.data(), part.size());
    terminated[part.size()] = '\0';
    const uint8_t focus = focusBoundary > cluster.begin
                              ? static_cast<uint8_t>(std::min<size_t>(focusBoundary - cluster.begin, part.size()))
                              : 0;
    if (previous) {
      width += renderer.getKerning(fontId, previous, firstCodepoint(part), previousStyle, tracking);
    }
    width += measureFocusWordWidth(renderer, fontId, std::string_view(terminated, part.size()), style, focus, tracking,
                                   spacing, renderedMetrics);
    previous = lastCodepoint(part);
    previousStyle = focus == part.size() ? static_cast<EpdFontFamily::Style>(style | EpdFontFamily::BOLD) : style;
  }
  return static_cast<uint16_t>(width);
}

// RTL draws the regular suffix on the left and the bold prefix on the right.
uint16_t measureFocusRtlSplitAdvance(const GfxRenderer& renderer, const int fontId, const std::string_view word,
                                     const EpdFontFamily::Style style, const uint8_t boundary,
                                     const int8_t characterSpacing, const bool renderedMetrics) {
  const auto suffix = word.substr(boundary);
  const int kerning = renderer.getKerning(fontId, firstCodepoint(suffix), lastCodepoint(word.substr(0, boundary)),
                                          style, characterSpacing);
  return measureWordWidth(renderer, fontId, suffix, style, characterSpacing, 100, renderedMetrics) + kerning;
}

// Focus boundaries for the two halves of a token split at `splitOffset`.
uint8_t focusBoundaryBefore(const uint8_t focusBoundary, const size_t splitOffset) {
  return static_cast<uint8_t>(std::min<size_t>(focusBoundary, splitOffset));
}
uint8_t focusBoundaryAfter(const uint8_t focusBoundary, const size_t splitOffset) {
  return focusBoundary > splitOffset ? static_cast<uint8_t>(focusBoundary - splitOffset) : 0;
}

// Checks if a UTF-8 codepoint should be counted as part of a word for Focus Reading
bool isWordCharacter(uint32_t cp) {
  // ASCII range (Catches 95%+ of characters immediately)
  if (cp < 128) {
    // Bitwise trick: (cp | 0x20) converts uppercase ASCII to lowercase.
    // This checks for A-Z and a-z mathematically, avoiding memory lookups and <cctype>
    return ((cp | 0x20) >= 'a' && (cp | 0x20) <= 'z') || cp == '\'';
  }

  // General Punctuation Block, Currency, Math, Arrows, & Symbols (0x2000 - 0x2BFF)
  if (cp >= 0x2000 && cp <= 0x2BFF) {
    // Explicitly allow smart quotes, reject all other general punctuation (em-dashes, etc.)
    return cp == 0x2018 || cp == 0x2019;
  }

  // Latin-1 Punctuation Block (0x00A1 - 0x00BF)
  if (cp >= 0x00A1 && cp <= 0x00BF) {
    // Allow ordinal indicators and micro sign, reject the rest (¡, ¿, «, », etc.)
    return cp == 0x00AA || cp == 0x00B5 || cp == 0x00BA;
  }

  // Rejects Two-em dash, Three-em dash, Double oblique hyphen, etc.
  if (cp >= 0x2E00 && cp <= 0x2E7F) return false;

  // Rejects Modifier Minus (0x02D7), Small Hyphen (0xFE63), and Fullwidth Hyphen (0xFF0D)
  if (cp == 0x02D7 || cp == 0xFE63 || cp == 0xFF0D) return false;
  // Assume all other Unicode ranges (accented letters, Cyrillic, Greek, etc.) are valid

  return true;
}

thai::BreakKind rankForBoundary(const bool continues, const bool noSpaceBefore, const EpdFontFamily::Style style) {
  if ((style & EpdFontFamily::RUBY_CONTINUE) != 0 || !TokenBoundary::allowsBreak(continues, noSpaceBefore)) {
    return thai::BreakKind::Prohibited;
  }
  return noSpaceBefore ? thai::BreakKind::Word : thai::BreakKind::Space;
}
}  // namespace

uint32_t ParsedText::visibleOffsetBaseAt(const size_t wordIndex) const {
  uint32_t base = visibleOffsetBase;
  for (const auto& rebase : visibleOffsetRebases) {
    if (rebase.wordIndex > wordIndex) break;
    base = rebase.base;
  }
  return base;
}

uint32_t ParsedText::visibleOffsetAt(const size_t wordIndex) const {
  if (wordIndex >= wordVisibleOffsetDeltas.size()) return 0;
  return visibleOffsetBaseAt(wordIndex) + wordVisibleOffsetDeltas[wordIndex];
}

uint32_t ParsedText::sourceOffsetAfter(const uint32_t start, const uint32_t renderedLength) const {
  uint32_t end = start + renderedLength;
  const auto* chunk =
      absorbedSourceCursor && start >= absorbedSourceCursorStart ? absorbedSourceCursor : absorbedSourceHead.get();
  while (chunk && chunk->base + chunk->deltas[chunk->count - 1] <= start) chunk = chunk->next.get();
  absorbedSourceCursor = chunk;
  absorbedSourceCursorStart = start;
  for (; chunk; chunk = chunk->next.get()) {
    const auto* first = chunk->deltas + chunk->begin;
    const auto* last = chunk->deltas + chunk->count;
    if (start >= chunk->base) first = std::upper_bound(first, last, start - chunk->base);
    for (; first != last; ++first) {
      if (chunk->base + *first > end) return end;
      ++end;
    }
  }
  return end;
}

bool ParsedText::recordAbsorbedSourceOffset(const uint32_t offset) {
  if (!absorbedSourceTail || absorbedSourceTail->count == 64 || offset < absorbedSourceTail->base ||
      offset - absorbedSourceTail->base > std::numeric_limits<uint16_t>::max()) {
    // About 140 bytes per chunk on C3; sparse and paragraph-lived, with no large growth copy.
    auto chunk = makeUniqueNoThrow<AbsorbedSourceChunk>();
    if (!chunk) {
      LOG_ERR("PTX", "OOM: NFC source offsets (%u bytes)", static_cast<unsigned>(sizeof(AbsorbedSourceChunk)));
      droppedWords = true;
      return false;
    }
    chunk->base = offset;
    auto* tail = chunk.get();
    if (absorbedSourceTail) {
      absorbedSourceTail->next = std::move(chunk);
    } else {
      absorbedSourceHead = std::move(chunk);
    }
    absorbedSourceTail = tail;
  }
  absorbedSourceTail->deltas[absorbedSourceTail->count++] = static_cast<uint16_t>(offset - absorbedSourceTail->base);
  return true;
}

void ParsedText::retireAbsorbedSourceOffsets(const uint32_t remainingStart) {
  absorbedSourceCursor = nullptr;
  while (absorbedSourceHead &&
         absorbedSourceHead->base + absorbedSourceHead->deltas[absorbedSourceHead->count - 1] <= remainingStart) {
    auto retired = std::move(absorbedSourceHead);
    absorbedSourceHead = std::move(retired->next);
  }
  if (!absorbedSourceHead) {
    absorbedSourceTail = nullptr;
  } else if (remainingStart >= absorbedSourceHead->base) {
    absorbedSourceHead->begin =
        std::upper_bound(absorbedSourceHead->deltas, absorbedSourceHead->deltas + absorbedSourceHead->count,
                         remainingStart - absorbedSourceHead->base) -
        absorbedSourceHead->deltas;
  }
}

void ParsedText::pushVisibleOffset(const uint32_t offset) {
  uint32_t base = visibleOffsetBase;
  if (wordVisibleOffsetDeltas.empty()) {
    visibleOffsetBase = offset;
    base = offset;
  } else if (!visibleOffsetRebases.empty()) {
    base = visibleOffsetRebases.back().base;
  }

  if (offset < base || offset - base > std::numeric_limits<uint16_t>::max()) {
    visibleOffsetRebases.push_back({wordVisibleOffsetDeltas.size(), offset});
    base = offset;
  }
  wordVisibleOffsetDeltas.push_back(static_cast<uint16_t>(offset - base));
}

void ParsedText::insertVisibleOffset(const size_t wordIndex, const uint32_t offset) {
  const uint32_t base = wordIndex > 0 ? visibleOffsetBaseAt(wordIndex - 1) : visibleOffsetBase;
  for (auto& rebase : visibleOffsetRebases) {
    if (rebase.wordIndex >= wordIndex) rebase.wordIndex++;
  }

  uint32_t insertionBase = base;
  if (offset < base || offset - base > std::numeric_limits<uint16_t>::max()) {
    const auto rebaseIt = std::find_if(visibleOffsetRebases.begin(), visibleOffsetRebases.end(),
                                       [wordIndex](const auto& rebase) { return rebase.wordIndex > wordIndex; });
    visibleOffsetRebases.insert(rebaseIt, {wordIndex, offset});
    insertionBase = offset;
  }
  wordVisibleOffsetDeltas.insert(wordVisibleOffsetDeltas.begin() + wordIndex,
                                 static_cast<uint16_t>(offset - insertionBase));
}

void ParsedText::eraseVisibleOffsetPrefix(const size_t count) {
  if (count >= wordVisibleOffsetDeltas.size()) {
    wordVisibleOffsetDeltas.clear();
    visibleOffsetRebases.clear();
    visibleOffsetBase = 0;
    retireAbsorbedSourceOffsets(UINT32_MAX);
    return;
  }

  const uint32_t remainingStart = visibleOffsetAt(count);
  retireAbsorbedSourceOffsets(remainingStart);
  const uint32_t newBase = visibleOffsetBaseAt(count);
  wordVisibleOffsetDeltas.erase(wordVisibleOffsetDeltas.begin(), wordVisibleOffsetDeltas.begin() + count);
  size_t writeIndex = 0;
  for (auto rebase : visibleOffsetRebases) {
    if (rebase.wordIndex <= count) continue;
    rebase.wordIndex -= count;
    visibleOffsetRebases[writeIndex++] = rebase;
  }
  visibleOffsetRebases.resize(writeIndex);
  visibleOffsetBase = newBase;
}

bool ParsedText::storeWord(const std::string_view text, WordStore::StoredWord& out) {
  if (wordStore.append(text.data(), text.size(), out)) return true;
  if (!droppedWords) {
    LOG_ERR("PTX", "OOM: dropping paragraph text (arena chunk alloc failed)");
  }
  droppedWords = true;
  return false;
}

void ParsedText::ensureTokenCapacity(const size_t additionalTokens) {
  if (additionalTokens == 0) return;
  const size_t requiredSize = words.size() + additionalTokens;
  size_t newCapacity = std::max<size_t>(16, wordStyles.capacity());
  while (newCapacity < requiredSize) newCapacity *= 2;
  if (wordStyles.capacity() < requiredSize) {
    wordStyles.reserve(newCapacity);
    wordContinues.reserve(newCapacity);
    wordNoSpaceBefore.reserve(newCapacity);
    wordFocusBoundary.reserve(newCapacity);
    wordLinkIds.reserve(newCapacity);
    wordSizeSlots.reserve(newCapacity);
    wordVisibleOffsetDeltas.reserve(newCapacity);
  }
  if (hasThaiTokens && wordBreakRanks.capacity() < requiredSize) wordBreakRanks.reserve(newCapacity);
  if (hasThaiTokens && wordThaiAnalyzed.capacity() < requiredSize) wordThaiAnalyzed.reserve(newCapacity);
}

void ParsedText::initializeThaiRanks() {
  if (hasThaiTokens) return;
  hasThaiTokens = true;
  wordBreakRanks.reserve(wordStyles.capacity());
  wordThaiAnalyzed.reserve(wordStyles.capacity());
  wordThaiAnalyzed.resize(words.size(), false);
  for (size_t i = 0; i < words.size(); ++i) {
    wordBreakRanks.push_back(rankForBoundary(wordContinues[i], wordNoSpaceBefore[i], wordStyles[i]));
  }
}

void ParsedText::setTokenBoundary(const size_t index, thai::BreakKind before) {
  if ((wordStyles[index] & EpdFontFamily::RUBY_CONTINUE) != 0) before = thai::BreakKind::Prohibited;
  wordContinues[index] = before != thai::BreakKind::Space;
  wordNoSpaceBefore[index] = before != thai::BreakKind::Space && before != thai::BreakKind::Prohibited;
  if (hasThaiTokens) wordBreakRanks[index] = before;
}

void ParsedText::appendToken(const std::string_view token, const EpdFontFamily::Style style, const bool continues,
                             const bool noSpaceBefore, const uint8_t focusBoundary, const uint32_t visibleOffset,
                             const uint8_t linkId, const bool padRuby, const uint8_t sizeSlot) {
  // The arena append is the fallible step. On failure, no parallel array changes.
  WordStore::StoredWord stored;
  if (!storeWord(token, stored)) return;
  ensureTokenCapacity(1);
  words.push_back(stored);
  // Small caps share the style byte's high bit with the discretionary-hyphen flag, so it
  // rides in the size slot instead.
  const auto storedStyle = static_cast<EpdFontFamily::Style>(style & ~EpdFontFamily::SMALL_CAPS);
  wordStyles.push_back(storedStyle);
  wordContinues.push_back(continues);
  wordNoSpaceBefore.push_back(noSpaceBefore);
  wordFocusBoundary.push_back(focusBoundary);
  wordLinkIds.push_back(linkId);
  wordSizeSlots.push_back(
      static_cast<uint8_t>(sizeSlot | ((style & EpdFontFamily::SMALL_CAPS) ? TextBlock::SMALL_CAPS_SLOT_FLAG : 0)));
  pushVisibleOffset(visibleOffset);
  if (hasThaiTokens) {
    wordBreakRanks.push_back(rankForBoundary(continues, noSpaceBefore, storedStyle));
    wordThaiAnalyzed.push_back(false);
  }
  if (padRuby && !rubyTexts.empty()) rubyTexts.resize(words.size());
}

void ParsedText::addAnalyzedToken(const std::string_view token, const EpdFontFamily::Style style,
                                  const thai::BreakKind before, const uint32_t visibleOffset, const uint8_t linkId,
                                  const uint8_t sizeSlot) {
  if (token.empty()) return;
  const size_t index = words.size();
  appendToken(token, style, before != thai::BreakKind::Space,
              before != thai::BreakKind::Space && before != thai::BreakKind::Prohibited, 0, visibleOffset, linkId, true,
              sizeSlot);
  if (words.size() == index) return;
  initializeThaiRanks();
  setTokenBoundary(index, before);
  wordThaiAnalyzed[index] = true;
}

void ParsedText::addWord(std::string word, const EpdFontFamily::Style fontStyle, const bool underline,
                         const bool attachToPrevious, const uint32_t visibleTextOffset, const uint8_t linkId,
                         const uint8_t sizeSlot, const bool noSpaceBefore) {
  addWordImpl(std::move(word), fontStyle, underline, attachToPrevious, visibleTextOffset, linkId, sizeSlot,
              noSpaceBefore, nullptr);
}

void ParsedText::addWordWithBoundary(std::string word, const EpdFontFamily::Style style, const bool underline,
                                     const thai::BreakKind before, const uint32_t visibleOffset, const uint8_t linkId,
                                     const uint8_t sizeSlot) {
  addWordImpl(std::move(word), style, underline, before != thai::BreakKind::Space, visibleOffset, linkId, sizeSlot,
              false, &before);
}

void ParsedText::addWordImpl(std::string word, const EpdFontFamily::Style fontStyle, const bool underline,
                             const bool attachToPrevious, const uint32_t visibleTextOffset, const uint8_t linkId,
                             const uint8_t sizeSlot, const bool noSpaceBefore, const thai::BreakKind* before) {
  if (word.empty()) return;

  // Preserve the existing NFC path for generic text (not analyzed Thai).
  // Composition runs once at ingestion; cached pages retain the resulting glyphs.
  struct SourceContext {
    ParsedText* text;
    uint32_t start;
  } sourceContext{this, visibleTextOffset};
  word = utf8ComposeNfc(
      word,
      [](const uint32_t offset, void* context) {
        const auto& source = *static_cast<SourceContext*>(context);
        return source.text->recordAbsorbedSourceOffset(source.start + offset);
      },
      &sourceContext);
  if (word.empty()) return;

  EpdFontFamily::Style baseStyle = fontStyle;
  if (underline) {
    baseStyle = static_cast<EpdFontFamily::Style>(baseStyle | EpdFontFamily::UNDERLINE);
  }
  const Utf8TextScan scan = utf8ScanText(word.c_str());
  hasComplexWord = hasComplexWord || scan.complexScript;
  const bool wordStartsRtl =
      !hasRtlWord && scan.rtl && BidiUtils::startsWithRtl(word.c_str(), RTL_PER_WORD_PROBE_DEPTH);

  bool firstEmittedToken = true;
  const auto emitToken = [&](std::string_view token, const EpdFontFamily::Style style, const bool continues,
                             const bool noSpaceBefore, const uint8_t focusBoundary, const uint32_t tokenOffset,
                             const bool padRuby) {
    const size_t index = words.size();
    appendToken(token, style, continues, noSpaceBefore, focusBoundary, tokenOffset, linkId, padRuby, sizeSlot);
    if (words.size() == index) return;
    if (firstEmittedToken && before) setTokenBoundary(index, *before);
    firstEmittedToken = false;
  };

  const auto pushToken = [&](std::string_view token, const bool continues, const bool noSpaceBefore,
                             const uint8_t focusBoundary, const uint32_t tokenOffset) {
    emitToken(token, baseStyle, continues, noSpaceBefore, focusBoundary, tokenOffset, true);
  };

  bool effectiveAttachToPrevious = attachToPrevious;
  bool effectiveNoSpaceBefore = noSpaceBefore;
  // Only a glued token (attachToPrevious == true, i.e. no whitespace separated it from the
  // previous one in the source) may be turned into a gap-less break opportunity. When real
  // whitespace separated the two words, that space is content and must be rendered: Korean
  // is a space-delimited script written in Hangul, which utf8IsCjkBreakable() covers.
  if (attachToPrevious && !words.empty() && endsWithBreakableHyphen(wordStore.view(words.back()))) {
    effectiveAttachToPrevious = true;
    effectiveNoSpaceBefore = true;
  } else if (attachToPrevious && !words.empty() &&
             CjkBreaks::hasBreakOpportunityBetween(lastCodepoint(wordStore.view(words.back())), firstCodepoint(word))) {
    effectiveAttachToPrevious = false;
    effectiveNoSpaceBefore = true;
  }

  if (auto breakOffsets = CjkBreaks::characterBreakByteOffsets(word); !breakOffsets.empty()) {
    // CJK-heavy paragraphs can push hundreds of tiny tokens quickly when CSS toggles
    // inline styles. Reserve once up front to avoid repeated vector growth reallocations.
    ensureTokenCapacity(breakOffsets.size() + 1);
    bool firstToken = true;
    size_t tokenStart = 0;
    uint32_t tokenVisibleOffset = visibleTextOffset;
    for (const size_t breakOffset : breakOffsets) {
      if (breakOffset <= tokenStart || breakOffset > word.size()) continue;
      const std::string_view token(word.data() + tokenStart, breakOffset - tokenStart);
      const bool attach = firstToken ? effectiveAttachToPrevious
                                     : (!words.empty() && endsWithBreakableHyphen(wordStore.view(words.back())));
      pushToken(token, attach, firstToken ? effectiveNoSpaceBefore : true,
                /*focusBoundary=*/0, tokenVisibleOffset);
      tokenVisibleOffset = sourceOffsetAfter(tokenVisibleOffset, countCodepoints(token));
      firstToken = false;
      tokenStart = breakOffset;
    }
    if (tokenStart < word.size()) {
      const bool attach = firstToken ? effectiveAttachToPrevious
                                     : (!words.empty() && endsWithBreakableHyphen(wordStore.view(words.back())));
      pushToken(std::string_view(word).substr(tokenStart), attach, firstToken ? effectiveNoSpaceBefore : true,
                /*focusBoundary=*/0, tokenVisibleOffset);
    }
    if (wordStartsRtl) {
      hasRtlWord = true;
    }
    return;
  }

  if (containsCjkBreakableCodepoint(word)) {
    pushToken(word, effectiveAttachToPrevious, effectiveNoSpaceBefore, /*focusBoundary=*/0, visibleTextOffset);
    if (wordStartsRtl) {
      hasRtlWord = true;
    }
    return;
  }

  // Already-bold text should stay fully bold; focus splitting would make its suffix regular later.
  // Complex-script words never take a focus split: each half would shape on its own.
  if (!this->focusReadingEnabled || (baseStyle & EpdFontFamily::BOLD) != 0 || scan.complexScript) {
    if (auto breakOffsets = explicitHyphenBreakByteOffsets(word, effectiveAttachToPrevious); !breakOffsets.empty()) {
      ensureTokenCapacity(breakOffsets.size() + 1);
      bool firstToken = true;
      size_t tokenStart = 0;
      uint32_t tokenVisibleOffset = visibleTextOffset;
      for (const size_t breakOffset : breakOffsets) {
        if (breakOffset <= tokenStart || breakOffset > word.size()) continue;
        const std::string_view token(word.data() + tokenStart, breakOffset - tokenStart);
        pushToken(token, firstToken ? effectiveAttachToPrevious : true, firstToken ? effectiveNoSpaceBefore : true,
                  /*focusBoundary=*/0, tokenVisibleOffset);
        tokenVisibleOffset = sourceOffsetAfter(tokenVisibleOffset, countCodepoints(token));
        firstToken = false;
        tokenStart = breakOffset;
      }
      if (tokenStart < word.size()) {
        pushToken(std::string_view(word).substr(tokenStart), firstToken ? effectiveAttachToPrevious : true,
                  firstToken ? effectiveNoSpaceBefore : true, /*focusBoundary=*/0, tokenVisibleOffset);
      }
      if (wordStartsRtl) {
        hasRtlWord = true;
      }
      return;
    }

    pushToken(word, effectiveAttachToPrevious, effectiveNoSpaceBefore, /*focusBoundary=*/0, visibleTextOffset);
    if (wordStartsRtl) {
      hasRtlWord = true;
    }
    return;
  }

  // --- FOCUS READING LOGIC BELOW ---

  // Worst case: a segment boundary on each byte (highly punctuated UTF-8 text).
  ensureTokenCapacity(word.length());

  // Lambda helper to process and push individual sub-segments of the string
  // Use std::string_view to avoid heap allocations when slicing
  auto processSegment = [&](std::string_view segment, bool isWord, bool attach, bool noSpaceBefore) {
    const unsigned char* wordBegin = reinterpret_cast<const unsigned char*>(word.data());
    const unsigned char* segmentBegin = reinterpret_cast<const unsigned char*>(segment.data());
    uint32_t segmentLength = 0;
    const unsigned char* offsetPtr = wordBegin;
    while (offsetPtr < segmentBegin) {
      utf8NextCodepoint(&offsetPtr);
      segmentLength++;
    }
    const uint32_t segmentOffset = sourceOffsetAfter(visibleTextOffset, segmentLength);
    if (!isWord) {
      // Punctuation and Numbers stay regular
      emitToken(segment, baseStyle, attach, noSpaceBefore, /*focusBoundary=*/0, segmentOffset, false);
    } else {
      size_t charCount = 0;
      const unsigned char* countPtr = reinterpret_cast<const unsigned char*>(segment.data());
      const unsigned char* countEnd = countPtr + segment.length();

      while (countPtr < countEnd) {
        utf8NextCodepoint(&countPtr);
        charCount++;
      }

      // Target 45% for 1-bold at 4 chars and 3-bold at 7 chars with floor truncation
      constexpr size_t FOCUS_READING_PERCENT = 45;
      size_t targetBoldChars = (charCount * FOCUS_READING_PERCENT) / 100;
      targetBoldChars = std::clamp<size_t>(targetBoldChars, 1, 9);

      if (targetBoldChars >= charCount) {
        // Whole segment is bold - no suffix split needed
        emitToken(segment, static_cast<EpdFontFamily::Style>(baseStyle | EpdFontFamily::BOLD), attach, noSpaceBefore,
                  /*focusBoundary=*/0, segmentOffset, false);
      } else {
        countPtr = reinterpret_cast<const unsigned char*>(segment.data());
        for (size_t i = 0; i < targetBoldChars; ++i) {
          utf8NextCodepoint(&countPtr);
        }
        size_t splitByteOffset = countPtr - reinterpret_cast<const unsigned char*>(segment.data());

        // One token carrying the emphasis as a byte boundary, so the word stays whole for the
        // hyphenator and the line breaker. The renderer applies BOLD to bytes [0, splitByteOffset).
        emitToken(segment, baseStyle, attach, noSpaceBefore,
                  static_cast<uint8_t>(std::min<size_t>(splitByteOffset, 255)), segmentOffset, false);
      }
    }
  };

  // Tokenize the string by alternating states (Word vs. Non-Word)
  const unsigned char* ptr = reinterpret_cast<const unsigned char*>(word.c_str());
  const unsigned char* end = ptr + word.length();

  const unsigned char* segmentStart = ptr;
  uint32_t firstCp = utf8NextCodepoint(&ptr);  // Consume the first char to determine initial state
  bool inWordSegment = isWordCharacter(firstCp);

  bool isFirstSegment = true;

  while (ptr < end) {
    const unsigned char* currentCpStart = ptr;
    uint32_t cp = utf8NextCodepoint(&ptr);
    bool isWordChar = isWordCharacter(cp);

    // Whenever the character type flips, slice off the segment we just completed and process it
    if (isWordChar != inWordSegment) {
      size_t segmentLen = currentCpStart - segmentStart;
      std::string_view segment(reinterpret_cast<const char*>(segmentStart), segmentLen);

      // Only the very first segment inherits the original attachToPrevious flag.
      // Every subsequent segment glues seamlessly to the prefix. After a visible explicit-hyphen
      // character, continues=true + noSpaceBefore=true records a breakable attachment: it may wrap,
      // but when it stays on the line it receives kerning only, never a space or justification.
      const bool breakAfterPrev =
          !isFirstSegment && !words.empty() && endsWithBreakableHyphen(wordStore.view(words.back()));
      processSegment(segment, inWordSegment, isFirstSegment ? effectiveAttachToPrevious : true,
                     isFirstSegment ? effectiveNoSpaceBefore : breakAfterPrev);

      // Setup for the next segment
      segmentStart = currentCpStart;
      inWordSegment = isWordChar;
      isFirstSegment = false;
    }
  }

  // Process the final remaining segment
  size_t segmentLen = end - segmentStart;
  std::string_view segment(reinterpret_cast<const char*>(segmentStart), segmentLen);
  const bool breakAfterPrev =
      !isFirstSegment && !words.empty() && endsWithBreakableHyphen(wordStore.view(words.back()));
  processSegment(segment, inWordSegment, isFirstSegment ? effectiveAttachToPrevious : true,
                 isFirstSegment ? effectiveNoSpaceBefore : breakAfterPrev);
  if (wordStartsRtl) {
    hasRtlWord = true;
  }
}

uint8_t ParsedText::addLinkTarget(const char* href) {
  if (!href || href[0] == '\0' || strnlen(href, FOOTNOTE_HREF_LEN) >= FOOTNOTE_HREF_LEN ||
      linkTargets.size() >= UINT8_MAX) {
    return 0;
  }
  linkTargets.emplace_back(href);
  return static_cast<uint8_t>(linkTargets.size());
}

bool ParsedText::linkTargetMatches(const uint8_t linkId, const char* href) const {
  return linkId > 0 && linkId <= linkTargets.size() && href && linkTargets[linkId - 1] == href;
}

void ParsedText::setRubyForWordAt(size_t index, const std::string& ruby) {
  if (index >= words.size()) return;
  if (rubyTexts.size() <= index) {
    rubyTexts.resize(words.size());
  }
  rubyTexts[index] = ruby;
}

void ParsedText::setRubyGroupAt(size_t startIndex, size_t count, const std::string& ruby) {
  if (startIndex >= words.size()) return;
  if (rubyTexts.size() <= startIndex) {
    rubyTexts.resize(words.size());
  }
  rubyTexts[startIndex] = ruby;
  for (size_t i = 1; i < count; i++) {
    size_t idx = startIndex + i;
    if (idx >= words.size()) break;
    if (rubyTexts.size() <= idx) {
      rubyTexts.resize(words.size());
    }
    rubyTexts[idx] = "";
    wordStyles[idx] =
        static_cast<EpdFontFamily::Style>(static_cast<uint8_t>(wordStyles[idx]) | EpdFontFamily::RUBY_CONTINUE);
    wordContinues[idx] = true;       // Prevent page breaker from splitting the Group Ruby!
    wordNoSpaceBefore[idx] = false;  // Ensure allowsBreak returns false!
    if (hasThaiTokens) wordBreakRanks[idx] = thai::BreakKind::Prohibited;
  }
}

void ParsedText::ensureRubyCapacity() {
  // No-op: rubyTexts is a std::deque (chunked growth, no capacity to pre-reserve
  // and no large contiguous reallocation to avoid). Kept for call-site stability.
}

int ParsedText::resolveFirstLineIndent(const bool isFirstLine, const GfxRenderer& renderer, const int fontId) const {
  if (firstLineConsumed || !isFirstLine || !isNaturalAlign) {
    return 0;
  }
  if (blockStyle.textIndentDefined && blockStyle.textIndent < 0) return blockStyle.textIndent;
  if (paragraphIndentSpaces == 0) return 0;
  return scaleSpace(renderer.getSpaceWidth(fontId, EpdFontFamily::REGULAR), wordSpacingPercent) * paragraphIndentSpaces;
}
// Consumes data to minimize memory usage
void ParsedText::layoutAndExtractLines(const GfxRenderer& renderer, const int fontId, const uint16_t viewportWidth,
                                       const std::function<void(std::unique_ptr<TextBlock>, uint32_t)>& processLine,
                                       const bool includeLastLine, const int8_t characterSpacing,
                                       const uint8_t wordSpacingPercent, const size_t maxLines,
                                       const bool* stopRequested) {
  thaiJustificationMetrics = false;
  if (words.empty() || maxLines == 0 || (stopRequested && *stopRequested)) {
    return;
  }
  // Measuring words and flattening lines both shape complex-script runs; the
  // memo makes the second pass reuse the first.
  const GfxRenderer::ShapingMemoScope shapingMemo(hasComplexWord);
  // Stamped here rather than at construction: the parser replaces blockStyle as CSS resolves.
  blockStyle.characterSpacing = characterSpacing;
  this->wordSpacingPercent = wordSpacingPercent;

  // Per-paragraph RTL auto-detection: only when CSS/HTML didn't explicitly set direction.
  // Explicit dir="ltr" must be respected and not overridden by content heuristic.
  if (!blockStyle.directionDefined && hasRtlWord) {
    // Check the first few words for RTL letter codepoints (no heap allocation).
    const size_t wordsToScan = std::min(words.size(), RTL_PARAGRAPH_PROBE_WORDS);
    for (size_t i = 0; i < wordsToScan; ++i) {
      if (BidiUtils::startsWithRtl(wordStore.cstr(words[i]), BidiUtils::RTL_PARAGRAPH_PROBE_DEPTH)) {
        blockStyle.isRtl = true;
        break;
      }
    }
  }

  isNaturalAlign =
      blockStyle.alignment == CssTextAlign::Justify || blockStyle.alignment == CssTextAlign::ThaiJustify ||
      (blockStyle.isRtl ? blockStyle.alignment == CssTextAlign::Right : blockStyle.alignment == CssTextAlign::Left);

  if (blockStyle.alignment == CssTextAlign::ThaiJustify) {
    for (size_t i = 0; i < words.size() && !thaiJustificationMetrics; ++i) {
      // Eligibility may be empty (malformed marks, numbers, atomic content, tiny
      // fonts). Presence, not spacing eligibility, selects the bounded policy.
      thaiJustificationMetrics = thai::containsThai(wordAt(i));
    }
  }
  if (thaiJustificationMetrics && hasThaiTokens) {
    size_t required = 0;
    for (size_t i = 0; i < words.size(); ++i) {
      const auto text = wordAt(i);
      if (text.size() > thai::MAX_DICTIONARY_WORD_CODEPOINTS * 3 && thai::containsThai(text)) {
        required = std::max(required, text.size() + 1);
      }
    }
    if (required > thaiPrefixCapacity) {
      // Long source spans exceed the stack buffer. Reuse one checked buffer
      // across prefix candidates and streaming layout calls.
      thaiPrefixScratch.reset();
      thaiPrefixCapacity = 0;
      auto scratch = makeUniqueNoThrow<char[]>(required);
      if (!scratch) {
        LOG_ERR("PTX", "Thai justification allocation failed");
        droppedWords = true;
        return;
      }
      thaiPrefixScratch = std::move(scratch);
      thaiPrefixCapacity = required;
    }
  }

  // Ensure SD card font glyph metrics are loaded before measuring word widths.
  // For flash-based fonts isSdCardFont() returns false and this block is skipped
  // entirely — no heap allocation. For SD card fonts this reads glyph metadata
  // (advanceX only, no bitmaps) for all unique codepoints in this paragraph so
  // that calculateWordWidths() can measure text without on-demand SD I/O.
  // Every size in the paragraph measures through its own font: the block font plus any
  // inline-size slots resolved by the parser.
  int32_t paragraphFonts[MAX_SIZE_SLOTS] = {fontId};
  size_t paragraphFontCount = 1;
  for (uint8_t slot = 1; slot < sizeSlotCount; ++slot) {
    const int32_t slotFont = sizeSlotFontIds[slot];
    if (slotFont != 0 && std::find(paragraphFonts, paragraphFonts + paragraphFontCount, slotFont) ==
                             paragraphFonts + paragraphFontCount) {
      paragraphFonts[paragraphFontCount++] = slotFont;
    }
  }
  const bool anySdFont = std::any_of(paragraphFonts, paragraphFonts + paragraphFontCount,
                                     [&renderer](const int32_t font) { return renderer.isSdCardFont(font); });
  if (anySdFont) {
    // Style mask: only ask the SD font to load advances for styles actually
    // used in this paragraph. Style index is the low two bits (regular/bold/
    // italic/bold-italic); the underline bit is irrelevant to advance metrics.
    uint8_t styleMask = 0;
    for (auto s : wordStyles) {
      styleMask |= static_cast<uint8_t>(1u << (static_cast<uint8_t>(s) & 0x03));
    }
    if (thaiJustificationMetrics) {
      for (size_t i = 0; i < words.size(); ++i) {
        if (wordFocusBoundary[i]) styleMask |= 1u << ((wordStyles[i] | EpdFontFamily::BOLD) & 0x03);
      }
      if (!rubyTexts.empty()) styleMask |= 1u;
    }
    if (styleMask == 0) styleMask = 0x01;  // defensive: regular only
    const bool includeSmallCaps = std::any_of(wordSizeSlots.begin(), wordSizeSlots.end(), [](const uint8_t slot) {
      return (slot & TextBlock::SMALL_CAPS_SLOT_FLAG) != 0;
    });
    // Hand the arena chunks over as packed NUL-separated word runs. Two small
    // pointer tables (~8 B per live chunk) instead of per-word iteration.
    std::vector<const char*> segments;
    std::vector<size_t> segmentLens;
    const size_t rubySegments =
        thaiJustificationMetrics
            ? std::count_if(rubyTexts.begin(), rubyTexts.end(), [](const std::string& ruby) { return !ruby.empty(); })
            : 0;
    segments.reserve(wordStore.chunkCount() + rubySegments);
    segmentLens.reserve(wordStore.chunkCount() + rubySegments);
    for (size_t i = 0; i < wordStore.chunkCount(); ++i) {
      const char* data = wordStore.chunkData(i);
      if (!data) continue;  // retired chunk
      segments.push_back(data);
      segmentLens.push_back(wordStore.chunkUsed(i));
    }
    if (thaiJustificationMetrics) {
      for (const auto& ruby : rubyTexts) {
        if (ruby.empty()) continue;
        segments.push_back(ruby.c_str());
        segmentLens.push_back(ruby.size() + 1);
      }
    }
    for (size_t i = 0; i < paragraphFontCount; ++i) {
      if (!renderer.isSdCardFont(paragraphFonts[i])) continue;
      const bool prepared = renderer.ensureSdCardFontReady(paragraphFonts[i], segments.data(), segmentLens.data(),
                                                           segments.size(), words.size() > 1, hyphenationEnabled,
                                                           styleMask, thaiJustificationMetrics, includeSmallCaps);
      if (thaiJustificationMetrics && !prepared) {
        if (paragraphFonts[i] != fontId) {
          // A sized variant that cannot prepare exact metrics falls back to the block font.
          LOG_ERR("PTX", "Thai metric preparation failed for a sized font; using the block font");
          for (uint8_t slot = 1; slot < sizeSlotCount; ++slot) {
            if (sizeSlotFontIds[slot] == paragraphFonts[i]) sizeSlotFontIds[slot] = 0;
          }
          continue;
        }
        LOG_ERR("PTX", "Thai justification metric preparation failed");
        droppedWords = true;
        return;
      }
    }
  }

  const int pageWidth = viewportWidth;
  auto wordWidths = calculateWordWidths(renderer, fontId);

  std::vector<size_t> lineBreakIndices;
  if (hasThaiTokens) {
    lineBreakIndices = computeThaiLineBreaks(renderer, fontId, pageWidth, wordWidths, maxLines);
  } else if (hyphenationEnabled || maxLines != SIZE_MAX) {
    // Bounded layout must leave words beyond the emitted lines unsplit for a later width.
    lineBreakIndices = computeHyphenatedLineBreaks(renderer, fontId, pageWidth, wordWidths, wordContinues,
                                                   wordNoSpaceBefore, maxLines);
  } else {
    lineBreakIndices = computeLineBreaks(renderer, fontId, pageWidth, wordWidths, wordContinues, wordNoSpaceBefore);
  }
  if (droppedWords || lineBreakIndices.empty()) return;
  const bool allLinesComputed = lineBreakIndices.back() == words.size();
  const size_t lineCount = lineBreakIndices.size() - (!includeLastLine && allLinesComputed ? 1 : 0);
  size_t maxLineWords = 0;
  std::unique_ptr<uint16_t[]> thaiScratch;
  if (thaiJustificationMetrics && lineCount && (lineCount > 1 || !allLinesComputed || !includeLastLine)) {
    size_t previous = 0;
    for (size_t i = 0; i < lineCount; ++i) {
      maxLineWords = std::max(maxLineWords, lineBreakIndices[i] - previous);
      previous = lineBreakIndices[i];
    }
    if (maxLineWords <= std::numeric_limits<size_t>::max() / (2 * sizeof(uint16_t))) {
      thaiScratch = makeUniqueNoThrow<uint16_t[]>(2 * maxLineWords);
    }
    if (!thaiScratch) {
      LOG_ERR("PTX", "Thai justification allocation failed");
      droppedWords = true;
      return;
    }
  }
  const std::span<uint16_t> thaiCounts(thaiScratch.get(), maxLineWords);
  const std::span<uint16_t> thaiBudgets(thaiScratch ? thaiScratch.get() + maxLineWords : nullptr, maxLineWords);

  const bool endIsKnown = includeLastLine && allLinesComputed;
  for (size_t i = 0; i < lineCount; ++i) {
    if (stopRequested && *stopRequested) return;
    linesAfterCurrent = endIsKnown ? static_cast<int>(lineCount - 1 - i) : -1;
    extractLine(i, pageWidth, wordWidths, wordContinues, wordNoSpaceBefore, lineBreakIndices, processLine, renderer,
                fontId, thaiCounts, thaiBudgets);
    if (droppedWords) return;
  }
  linesAfterCurrent = -1;

  // Remove consumed words so size() reflects only remaining words
  if (lineCount > 0) {
    firstLineConsumed = true;
    paragraphStartEmitted = true;

    const size_t consumed = lineBreakIndices[lineCount - 1];
    for (size_t i = 0; i < consumed; ++i) {
      wordStore.release(words[i]);  // retires arena chunks as lines are consumed
    }
    words.erase(words.begin(), words.begin() + consumed);
    wordStyles.erase(wordStyles.begin(), wordStyles.begin() + consumed);
    wordContinues.erase(wordContinues.begin(), wordContinues.begin() + consumed);
    wordNoSpaceBefore.erase(wordNoSpaceBefore.begin(), wordNoSpaceBefore.begin() + consumed);
    wordFocusBoundary.erase(wordFocusBoundary.begin(), wordFocusBoundary.begin() + consumed);
    wordLinkIds.erase(wordLinkIds.begin(), wordLinkIds.begin() + consumed);
    wordSizeSlots.erase(wordSizeSlots.begin(), wordSizeSlots.begin() + consumed);
    if (hasThaiTokens) {
      wordBreakRanks.erase(wordBreakRanks.begin(), wordBreakRanks.begin() + consumed);
      wordThaiAnalyzed.erase(wordThaiAnalyzed.begin(), wordThaiAnalyzed.begin() + consumed);
    }
    eraseVisibleOffsetPrefix(consumed);
    if (!rubyTexts.empty()) {
      const size_t rtConsumed = std::min(consumed, rubyTexts.size());
      rubyTexts.erase(rubyTexts.begin(), rubyTexts.begin() + rtConsumed);
    }
  }
}

// The first word of a line may have its ruby characters wider than the word (the base text). In that case, we need to
// move the base text to the right a bit so that ruby text doesn't overflow the left border, and it is still centered
// over the base text. This function calculates how much we need to move the base text to the right.
int ParsedText::calculateRubyExtraStartOffset(const size_t wordIdx, const size_t maxWordIdx,
                                              const GfxRenderer& renderer, const int fontId) const {
  if (rubyTexts.empty() || wordIdx >= rubyTexts.size() || rubyTexts[wordIdx].empty() ||
      (wordStyles[wordIdx] & EpdFontFamily::RUBY_CONTINUE) != 0) {
    return 0;
  }

  size_t groupWordCount = 1;
  while (wordIdx + groupWordCount < maxWordIdx &&
         (wordStyles[wordIdx + groupWordCount] & EpdFontFamily::RUBY_CONTINUE) != 0) {
    groupWordCount++;
  }
  int groupActualWidth = 0;
  for (size_t k = 0; k < groupWordCount; ++k) {
    groupActualWidth +=
        measureFocusWordWidth(renderer, fontId, wordAt(wordIdx + k), getWordStyleAt(wordIdx + k),
                              thaiJustificationMetrics ? wordFocusBoundary[wordIdx + k] : 0,
                              blockStyle.characterSpacing, wordSpacingPercent, thaiJustificationMetrics);
  }
  const int rubyWidth = renderer.getTextAdvanceX(
      fontId, rubyTexts[wordIdx].c_str(), EpdFontFamily::SUP, blockStyle.characterSpacing, BidiUtils::BidiBaseDir::AUTO,
      thaiJustificationMetrics ? GfxRenderer::TextMeasureMode::Rendered : GfxRenderer::TextMeasureMode::Layout);
  if (rubyWidth <= groupActualWidth) {
    return 0;
  }

  // The ruby extends past the first base character by 1 unit (1 / 2M of the difference).
  // At the start of a line there is no preceding character to absorb overhang, so this
  // 1 unit must be reserved as a visual indent so ruby does not overflow the left margin.
  return (rubyWidth - groupActualWidth) / (2 * static_cast<int>(groupWordCount));
}

// The last ruby group on a line may have its ruby characters wider than the group's base text.
// The right unit of overhang protrudes past the last base character. This function returns
// the amount of right-margin space that must be reserved so the ruby does not overflow the right
// border. It mirrors calculateRubyExtraStartOffset.
int ParsedText::calculateRubyExtraEndOffset(const size_t lineStartIdx, const size_t lineBreakIdx,
                                            const GfxRenderer& renderer, const int fontId) const {
  if (rubyTexts.empty() || lineBreakIdx == 0 || lineStartIdx >= lineBreakIdx) {
    return 0;
  }

  // Walk backwards from the last word to find the leader of the last ruby group on the line.
  size_t leaderIdx = lineBreakIdx - 1;
  while (leaderIdx > lineStartIdx && (wordStyles[leaderIdx] & EpdFontFamily::RUBY_CONTINUE) != 0) {
    leaderIdx--;
  }

  // leaderIdx must be a ruby group leader (non-empty ruby, no RUBY_CONTINUE flag).
  if (leaderIdx >= rubyTexts.size() || rubyTexts[leaderIdx].empty() ||
      (wordStyles[leaderIdx] & EpdFontFamily::RUBY_CONTINUE) != 0) {
    return 0;
  }

  // Measure the group.
  int groupActualWidth = 0;
  for (size_t k = leaderIdx; k < lineBreakIdx; ++k) {
    groupActualWidth += measureFocusWordWidth(
        renderer, fontId, wordAt(k), getWordStyleAt(k), thaiJustificationMetrics ? wordFocusBoundary[k] : 0,
        blockStyle.characterSpacing, wordSpacingPercent, thaiJustificationMetrics);
  }
  const int rubyWidth = renderer.getTextAdvanceX(
      fontId, rubyTexts[leaderIdx].c_str(), EpdFontFamily::SUP, blockStyle.characterSpacing,
      BidiUtils::BidiBaseDir::AUTO,
      thaiJustificationMetrics ? GfxRenderer::TextMeasureMode::Rendered : GfxRenderer::TextMeasureMode::Layout);
  if (rubyWidth <= groupActualWidth) {
    return 0;
  }

  const int m = static_cast<int>(lineBreakIdx - leaderIdx);
  const int delta = rubyWidth - groupActualWidth;
  return delta - (delta * (2 * m - 1)) / (2 * m);
}

int ParsedText::wordFontId(const size_t wordIndex, const int blockFontId) const {
  const uint8_t slot = wordSizeSlots[wordIndex] & ~TextBlock::SMALL_CAPS_SLOT_FLAG;
  return slot == 0 || sizeSlotFontIds[slot] == 0 ? blockFontId : sizeSlotFontIds[slot];
}

uint8_t ParsedText::sizeSlotFor(const float scale, const uint32_t family) {
  // Once the slots run out, prefer the nearest size in the same family.
  uint8_t nearest = 1;
  const auto distance = [&](const uint8_t slot) {
    return std::fabs(sizeSlotScales[slot] - scale) + (sizeSlotFamilies[slot] == family ? 0.0f : 100.0f);
  };
  for (uint8_t slot = 1; slot < sizeSlotCount; ++slot) {
    if (sizeSlotFamilies[slot] == family && std::fabs(sizeSlotScales[slot] - scale) < 0.01f) return slot;
    if (distance(slot) < distance(nearest)) nearest = slot;
  }
  if (sizeSlotCount < MAX_SIZE_SLOTS) {
    sizeSlotScales[sizeSlotCount] = scale;
    sizeSlotFamilies[sizeSlotCount] = family;
    return sizeSlotCount++;
  }
  return nearest;
}

std::vector<uint16_t> ParsedText::calculateWordWidths(const GfxRenderer& renderer, const int fontId) {
  std::vector<uint16_t> wordWidths;
  wordWidths.reserve(words.size());

  for (size_t i = 0; i < words.size(); ++i) {
    wordWidths.push_back(measureFocusWordWidth(renderer, wordFontId(i, fontId), wordAt(i), getWordStyleAt(i),
                                               wordFocusBoundary[i], blockStyle.characterSpacing, wordSpacingPercent,
                                               thaiJustificationMetrics));
  }

  // Adjust widths for ruby groups to comply with JLReq standards
  if (!rubyTexts.empty()) {
    struct RubyGroupInfo {
      size_t start;
      size_t count;
      int baseWidth;
      int rubyWidth;
      int leftStickOut;
      int rightStickOut;
      int firstCharWidth;
      int lastCharWidth;
    };

    std::vector<RubyGroupInfo> groups;
    for (size_t i = 0; i < words.size(); ++i) {
      if (i < rubyTexts.size() && !rubyTexts[i].empty() && (wordStyles[i] & EpdFontFamily::RUBY_CONTINUE) == 0) {
        RubyGroupInfo g;
        g.start = i;
        g.baseWidth = wordWidths[i];
        g.count = 1;
        while (i + g.count < words.size() && (wordStyles[i + g.count] & EpdFontFamily::RUBY_CONTINUE) != 0) {
          g.baseWidth += wordWidths[i + g.count];
          g.count++;
        }
        g.rubyWidth = renderer.getTextAdvanceX(
            fontId, rubyTexts[i].c_str(), EpdFontFamily::SUP, blockStyle.characterSpacing, BidiUtils::BidiBaseDir::AUTO,
            thaiJustificationMetrics ? GfxRenderer::TextMeasureMode::Rendered : GfxRenderer::TextMeasureMode::Layout);

        const int delta = g.rubyWidth - g.baseWidth;
        if (delta > 0) {
          const int totalUnits = 2 * static_cast<int>(g.count);
          g.leftStickOut = delta / totalUnits;
          g.rightStickOut = delta - (delta * (totalUnits - 1)) / totalUnits;
        } else {
          g.leftStickOut = 0;
          g.rightStickOut = 0;
        }

        char firstChar[5] = {}, lastChar[5] = {};
        utf8AppendCodepoint(firstChar, firstCodepoint(rubyTexts[i]));
        utf8AppendCodepoint(lastChar, lastCodepoint(rubyTexts[i]));

        g.firstCharWidth = renderer.getTextAdvanceX(fontId, firstChar, EpdFontFamily::SUP, blockStyle.characterSpacing);
        g.lastCharWidth = renderer.getTextAdvanceX(fontId, lastChar, EpdFontFamily::SUP, blockStyle.characterSpacing);

        groups.push_back(g);
        i += g.count - 1;
      }
    }

    // Adjust widths based on adjacent characters and group-to-group spacing
    for (size_t gIdx = 0; gIdx < groups.size(); ++gIdx) {
      const auto& g = groups[gIdx];
      const size_t nextIdx = g.start + g.count;
      const int delta = g.rubyWidth - g.baseWidth;

      // 1. Spacing between base characters inside the group (if M >= 2 and ruby is wider)
      if (g.count >= 2 && delta > 0) {
        const int totalUnits = 2 * static_cast<int>(g.count);
        int prevCumulative = g.leftStickOut;
        for (size_t k = 0; k + 1 < g.count; ++k) {
          const int targetUnits = 1 + 2 * (static_cast<int>(k) + 1);
          const int nextCumulative = (delta * targetUnits) / totalUnits;
          wordWidths[g.start + k] += (nextCumulative - prevCumulative);
          prevCumulative = nextCumulative;
        }
      }

      const bool prevIsAdjacentRuby = (gIdx > 0 && groups[gIdx - 1].start + groups[gIdx - 1].count == g.start);
      const bool nextIsAdjacentRuby = (gIdx + 1 < groups.size() && groups[gIdx + 1].start == nextIdx);

      // 2. Preceding character (left overhang into regular text)
      if (g.start > 0 && !prevIsAdjacentRuby && g.leftStickOut > 0) {
        // Chromium would use something like `wordWidths[g.start - 1] / 2`, but
        // when two text blocks have ruby annotations twice as wide as their base
        // text and are separated by a half-width Latin letter, as in
        // `<ruby>諺<rt>ことわざ</rt></ruby>L<ruby>諺<rt>ことわざ</rt></ruby>`,
        // the two ruby annotation blocks would touch, potentially causing readers
        // to misread them. Chromium has additional code to handle this case, but
        // I want to avoid adding that complexity, so I use
        // `wordWidths[g.start - 1] / 4` instead of `/ 2`. A quarter of a kana's
        // width in the base text is equivalent to half a kana's width in the ruby
        // annotation, which is why I chose 4 as the divisor.
        const int maxLeftOverhang = std::min(g.firstCharWidth / 2, wordWidths[g.start - 1] / 4);
        if (g.leftStickOut > maxLeftOverhang) {
          wordWidths[g.start - 1] += (g.leftStickOut - maxLeftOverhang);
        }
      }

      // 3. Succeeding character (adjacent ruby collision or right overhang into regular text)
      if (nextIdx < words.size()) {
        if (nextIsAdjacentRuby) {
          const int collision = g.rightStickOut + groups[gIdx + 1].leftStickOut;
          if (collision > 0) {
            wordWidths[g.start + g.count - 1] += collision;
          }
        } else if (g.rightStickOut > 0) {
          const int maxRightOverhang = std::min(g.lastCharWidth / 2, wordWidths[nextIdx] / 4);
          if (g.rightStickOut > maxRightOverhang) {
            wordWidths[g.start + g.count - 1] += (g.rightStickOut - maxRightOverhang);
          }
        }
      }
    }
  }

  return wordWidths;
}

int ParsedText::tokenGap(const size_t index, const GfxRenderer& renderer, const int fontId) const {
  if (wordContinues[index]) {
    return renderer.getKerning(fontId, lastCodepoint(wordAt(index - 1)), firstCodepoint(wordAt(index)),
                               getWordStyleAt(index - 1), blockStyle.characterSpacing);
  }
  if (wordNoSpaceBefore[index]) return blockStyle.characterSpacing;
  return scaleSpace(renderer.getSpaceAdvance(fontId, lastCodepoint(wordAt(index - 1)), firstCodepoint(wordAt(index)),
                                             getWordStyleAt(index - 1)),
                    wordSpacingPercent);
}

bool ParsedText::splitThaiToken(const size_t index, const size_t offset, const thai::BreakKind rank,
                                const GfxRenderer& renderer, const int fontId, std::vector<uint16_t>& widths) {
  const auto text = wordAt(index);
  if (!offset || offset >= text.size()) return false;
  const auto prefix = text.substr(0, offset);
  WordStore::StoredWord stored;
  // Only the committed prefix is copied into the existing arena. The suffix
  // retains the original entry's release obligation; no 200-byte parser limit.
  if (!wordStore.append(prefix.data(), prefix.size(), stored)) return false;
  const auto suffix = WordStore::suffix(words[index], offset);
  const auto style = getWordStyleAt(index);
  const auto suffixStyle = wordStyles[index];  // a discretionary hyphen stays with the suffix
  const auto focus = wordFocusBoundary[index];
  const uint32_t visible = sourceOffsetAfter(visibleOffsetAt(index), countCodepoints(prefix));
  ensureTokenCapacity(1);
  words[index] = stored;
  words.insert(words.begin() + index + 1, suffix);
  // Small caps live in the size slot; its bit is the discretionary-hyphen flag in wordStyles.
  wordStyles[index] = static_cast<EpdFontFamily::Style>(style & ~EpdFontFamily::SMALL_CAPS);
  wordStyles.insert(wordStyles.begin() + index + 1, suffixStyle);
  wordContinues.insert(wordContinues.begin() + index + 1, true);
  wordNoSpaceBefore.insert(wordNoSpaceBefore.begin() + index + 1, true);
  wordBreakRanks.insert(wordBreakRanks.begin() + index + 1, rank);
  const bool analyzed = wordThaiAnalyzed[index];
  wordThaiAnalyzed.insert(wordThaiAnalyzed.begin() + index + 1, analyzed);
  wordFocusBoundary[index] = focusBoundaryBefore(focus, offset);
  wordFocusBoundary.insert(wordFocusBoundary.begin() + index + 1, focusBoundaryAfter(focus, offset));
  wordLinkIds.insert(wordLinkIds.begin() + index + 1, wordLinkIds[index]);
  wordSizeSlots.insert(wordSizeSlots.begin() + index + 1, wordSizeSlots[index]);
  insertVisibleOffset(index + 1, visible);
  if (!rubyTexts.empty()) rubyTexts.insert(rubyTexts.begin() + index + 1, "");
  const int tokenFont = wordFontId(index, fontId);
  widths[index] = measureFocusWordWidth(renderer, tokenFont, wordAt(index), style, wordFocusBoundary[index],
                                        blockStyle.characterSpacing, wordSpacingPercent, thaiJustificationMetrics);
  widths.insert(widths.begin() + index + 1,
                measureFocusWordWidth(renderer, tokenFont, wordAt(index + 1), style, wordFocusBoundary[index + 1],
                                      blockStyle.characterSpacing, wordSpacingPercent, thaiJustificationMetrics));
  return true;
}

size_t ParsedText::splitThaiGroup(const size_t begin, const size_t end, const int availableWidth,
                                  const GfxRenderer& renderer, const int fontId, std::vector<uint16_t>& widths) {
  // Ruby and NBSP attachment groups are atomic even when wider than the page.
  for (size_t i = begin; i < end; ++i) {
    if ((i < rubyTexts.size() && !rubyTexts[i].empty()) || (wordStyles[i] & EpdFontFamily::RUBY_CONTINUE) ||
        wordAt(i).find(' ') != std::string_view::npos)
      return end;
  }

  size_t chosenToken = end, chosenOffset = 0, chosenBytes = 0;
  size_t firstToken = end, firstOffset = 0;
  size_t bytesBefore = 0;
  int widthBefore = 0;
  for (size_t i = begin; i < end; ++i) {
    const auto text = wordAt(i);
    if (i > begin) widthBefore += tokenGap(i, renderer, fontId);
    // Punctuation units (notably ฯลฯ and ...) must never be split internally.
    const bool thaiToken = thai::containsThai(text) && !thai::punctuationUnitBytes(text, 0, true);
    if (thaiJustificationMetrics && thaiToken && text.size() > thai::MAX_DICTIONARY_WORD_CODEPOINTS * 3) {
      memcpy(thaiPrefixScratch.get(), text.data(), text.size());
      thaiPrefixScratch[text.size()] = '\0';
    }
    size_t offset = 0;
    thai::Cluster cluster{};
    while (thaiToken && thai::nextCluster(text, offset, cluster, true)) {
      if (!cluster.valid) break;  // malformed source keeps its legacy fallback intact
      const bool internal = offset < text.size();
      const bool boundary = !internal && i + 1 < end;
      if (!internal && !boundary) continue;
      const uint32_t left = lastCodepoint(text.substr(0, offset));
      const uint32_t right = internal ? firstCodepoint(text.substr(offset)) : firstCodepoint(wordAt(i + 1));
      if (thai::prohibitsBreak(left, right)) continue;
      if (boundary && !TokenBoundary::allowsBreak(wordContinues[i + 1], wordNoSpaceBefore[i + 1]) &&
          !thai::containsThai(wordAt(i + 1)))
        continue;
      const int width =
          widthBefore +
          (internal ? measureThaiPrefix(renderer, wordFontId(i, fontId), text.substr(0, offset), getWordStyleAt(i),
                                        focusBoundaryBefore(wordFocusBoundary[i], offset), blockStyle.characterSpacing,
                                        wordSpacingPercent, thaiJustificationMetrics, thaiPrefixScratch.get())
                    : widths[i]);
      if (firstToken == end) {
        firstToken = i;
        firstOffset = offset;
      }
      if (width <= availableWidth) {
        chosenToken = i;
        chosenOffset = offset;
        chosenBytes = bytesBefore + offset;
      } else {
        // One complete overwide cluster still makes progress; never cut inside.
        break;
      }
    }
    widthBefore += widths[i];
    bytesBefore += text.size();
    if (widthBefore > availableWidth && firstToken != end) break;
  }

  thai::BreakKind rank = thai::BreakKind::Emergency;
  if (chosenToken != end) {
    // A dictionary word is at most 70 Thai scalars. Only an overwide group
    // reaches here; this bounded stack view also covers words split by markup.
    char compound[thai::MAX_DICTIONARY_WORD_CODEPOINTS * 3];
    size_t length = 0;
    bool complete = true;
    for (size_t i = begin; i < end; ++i) {
      const auto text = wordAt(i);
      if (text.size() > sizeof(compound) - length) {
        complete = false;
        break;
      }
      memcpy(compound + length, text.data(), text.size());
      length += text.size();
    }
    if (complete) {
      const thai::ThaiDictionary dictionary;
      const size_t split = thai::dictionarySplit(std::string_view(compound, length), chosenBytes, dictionary);
      if (split) {
        size_t remaining = split;
        for (size_t i = begin; i < end; ++i) {
          if (remaining <= wordAt(i).size()) {
            chosenToken = i;
            chosenOffset = remaining;
            rank = thai::BreakKind::Word;
            break;
          }
          remaining -= wordAt(i).size();
        }
      }
    }
  } else {
    chosenToken = firstToken;
    chosenOffset = firstOffset;
  }
  if (chosenToken == end) return end;  // indivisible overwide attachment
  if (chosenOffset == wordAt(chosenToken).size()) {
    setTokenBoundary(chosenToken + 1, rank);
    return chosenToken + 1;
  }
  return splitThaiToken(chosenToken, chosenOffset, rank, renderer, fontId, widths) ? chosenToken + 1 : end;
}

std::vector<size_t> ParsedText::computeThaiLineBreaks(const GfxRenderer& renderer, const int fontId,
                                                      const int pageWidth, std::vector<uint16_t>& widths,
                                                      const size_t maxLines) {
  std::vector<size_t> breaks;
  size_t start = 0;
  while (start < words.size() && breaks.size() < maxLines) {
    const int available = pageWidth - resolveFirstLineIndent(start == 0, renderer, fontId);
    int width = calculateRubyExtraStartOffset(start, words.size(), renderer, fontId);
    size_t chosen = 0;
    size_t i = start;
    for (; i < words.size(); ++i) {
      if (i > start) width += tokenGap(i, renderer, fontId);
      width += widths[i];
      const size_t next = i + 1;
      const bool legal =
          next == words.size() || (wordBreakRanks[next] != thai::BreakKind::Prohibited &&
                                   TokenBoundary::allowsBreak(wordContinues[next], wordNoSpaceBefore[next]));
      const int edge = calculateRubyExtraEndOffset(start, next, renderer, fontId);
      if (width + edge <= available) {
        if (next == words.size()) {
          i = next;
          break;
        }
        // Fill the line at any ordinary boundary; cluster cuts remain an emergency fallback.
        if (legal && wordBreakRanks[next] != thai::BreakKind::Emergency) chosen = next;
        continue;
      }
      if (chosen) {
        i = chosen;
        break;
      }
      // No whole word/run fits. Finish protected attachments before looking for
      // dictionary or cluster cuts. A full streaming window is not a word end.
      size_t end = next;
      while (end < words.size() && (wordBreakRanks[end] == thai::BreakKind::Prohibited ||
                                    !TokenBoundary::allowsBreak(wordContinues[end], wordNoSpaceBefore[end])))
        ++end;
      bool containsThai = false;
      for (size_t k = start; k < end; ++k) containsThai |= thai::containsThai(wordAt(k));
      if (containsThai) {
        i = splitThaiGroup(start, end, available - calculateRubyExtraStartOffset(start, end, renderer, fontId),
                           renderer, fontId, widths);
      } else if (end == start + 1 && (start >= rubyTexts.size() || rubyTexts[start].empty()) &&
                 (wordStyles[start] & EpdFontFamily::RUBY_CONTINUE) == 0 &&
                 hyphenateWordAtIndex(start, available, renderer, fontId, widths, true)) {
        i = start + 1;
      } else {
        i = end;
      }
      break;
    }
    breaks.push_back(i);
    start = i;
  }
  return breaks;
}

std::vector<size_t> ParsedText::computeLineBreaks(const GfxRenderer& renderer, const int fontId, const int pageWidth,
                                                  std::vector<uint16_t>& wordWidths, std::vector<bool>& continuesVec,
                                                  std::vector<bool>& noSpaceBeforeVec) {
  if (words.empty()) {
    return {};
  }

  const int firstLineIndent = resolveFirstLineIndent(true, renderer, fontId);

  // Ensure any word that would overflow even as the first entry on a line is split using fallback hyphenation.
  for (size_t i = 0; i < wordWidths.size(); ++i) {
    // First word needs to fit in reduced width if there's an indent
    const int effectiveWidth = i == 0 ? pageWidth - firstLineIndent : pageWidth;
    while (wordWidths[i] > effectiveWidth) {
      if (!hyphenateWordAtIndex(i, effectiveWidth, renderer, fontId, wordWidths, /*allowFallbackBreaks=*/true)) {
        break;
      }
    }
  }

  const size_t totalWordCount = words.size();

  // DP table to store the minimum badness (cost) of lines starting at index i
  std::vector<int> dp(totalWordCount);
  // 'ans[i]' stores the index 'j' of the *last word* in the optimal line starting at 'i'
  std::vector<size_t> ans(totalWordCount);

  // Base Case
  dp[totalWordCount - 1] = 0;
  ans[totalWordCount - 1] = totalWordCount - 1;

  for (int i = totalWordCount - 2; i >= 0; --i) {
    int currlen = 0;
    dp[i] = MAX_COST;

    // First line has reduced width due to text-indent
    const int effectivePageWidth = i == 0 ? pageWidth - firstLineIndent : pageWidth;

    for (size_t j = i; j < totalWordCount; ++j) {
      // Add space before word j, unless it's the first word on the line or a continuation
      int gap = 0;
      if (j > static_cast<size_t>(i) && continuesVec[j]) {
        // Attached and breakable-attached boundaries both use kerning when kept on one line.
        gap = renderer.getKerning(fontId, lastCodepoint(wordAt(j - 1)), firstCodepoint(wordAt(j)),
                                  getWordStyleAt(j - 1), blockStyle.characterSpacing);
      } else if (j > static_cast<size_t>(i) && noSpaceBeforeVec[j]) {
        gap = blockStyle.characterSpacing;
      } else if (j > static_cast<size_t>(i)) {
        gap = scaleSpace(renderer.getSpaceAdvance(fontId, lastCodepoint(wordAt(j - 1)), firstCodepoint(wordAt(j)),
                                                  getWordStyleAt(j - 1)),
                         wordSpacingPercent);
      }

      // Calculate extraStartOffset for the first word on the line (i) (protect left margin)
      const int extraStartOffset = (j == i) ? calculateRubyExtraStartOffset(i, totalWordCount, renderer, fontId) : 0;

      currlen += wordWidths[j] + gap + (j == i ? extraStartOffset : 0);

      if (currlen > effectivePageWidth) {
        break;
      }

      // A normal continuation is unbreakable. continues=true + noSpaceBefore=true is the compact
      // breakable-attachment state used after explicit hyphen characters.
      if (j + 1 < totalWordCount && !TokenBoundary::allowsBreak(continuesVec[j + 1], noSpaceBeforeVec[j + 1])) {
        continue;
      }

      const int extraEndOffset = calculateRubyExtraEndOffset(i, j + 1, renderer, fontId);

      if (currlen + extraEndOffset > effectivePageWidth) {
        continue;  // Cannot split here as it would overflow the right margin
      }

      int cost;
      if (j == totalWordCount - 1) {
        cost = 0;  // Last line
      } else {
        const int remainingSpace = effectivePageWidth - currlen;
        // Use long long for the square to prevent overflow
        const long long cost_ll = static_cast<long long>(remainingSpace) * remainingSpace + dp[j + 1];

        if (cost_ll > MAX_COST) {
          cost = MAX_COST;
        } else {
          cost = static_cast<int>(cost_ll);
        }
      }

      // Favor longer lines when line-breaking costs are equal, to avoid unnecessary short lines in Chinese and Japanese
      // text.
      if (cost <= dp[i]) {
        dp[i] = cost;
        ans[i] = j;  // j is the index of the last word in this optimal line
      }
    }

    // Handle oversized word: if no valid configuration found, force single-word line
    // This prevents cascade failure where one oversized word breaks all preceding words
    if (dp[i] == MAX_COST) {
      ans[i] = i;  // Just this word on its own line
      // Inherit cost from next word to allow subsequent words to find valid configurations
      if (i + 1 < static_cast<int>(totalWordCount)) {
        dp[i] = dp[i + 1];
      } else {
        dp[i] = 0;
      }
    }
  }

  // Stores the index of the word that starts the next line (last_word_index + 1)
  std::vector<size_t> lineBreakIndices;
  size_t currentWordIndex = 0;

  while (currentWordIndex < totalWordCount) {
    size_t nextBreakIndex = ans[currentWordIndex] + 1;

    // Safety check: prevent infinite loop if nextBreakIndex doesn't advance
    if (nextBreakIndex <= currentWordIndex) {
      // Force advance by at least one word to avoid infinite loop
      nextBreakIndex = currentWordIndex + 1;
    }

    lineBreakIndices.push_back(nextBreakIndex);
    currentWordIndex = nextBreakIndex;
  }

  return lineBreakIndices;
}

// Builds break indices while opportunistically splitting the word that would overflow the current line.
std::vector<size_t> ParsedText::computeHyphenatedLineBreaks(const GfxRenderer& renderer, const int fontId,
                                                            const int pageWidth, std::vector<uint16_t>& wordWidths,
                                                            std::vector<bool>& continuesVec,
                                                            std::vector<bool>& noSpaceBeforeVec,
                                                            const size_t maxLines) {
  const int firstLineIndent = resolveFirstLineIndent(true, renderer, fontId);

  std::vector<size_t> lineBreakIndices;
  size_t currentIndex = 0;
  bool isFirstLine = !firstLineConsumed;

  while (currentIndex < wordWidths.size() && lineBreakIndices.size() < maxLines) {
    const size_t lineStart = currentIndex;
    size_t lastFittingBreak = lineStart;
    int lineWidth = calculateRubyExtraStartOffset(lineStart, wordWidths.size(), renderer, fontId);

    // First line has reduced width due to text-indent
    const int effectivePageWidth = isFirstLine ? pageWidth - firstLineIndent : pageWidth;

    // Consume as many words as possible for current line, splitting when prefixes fit
    while (currentIndex < wordWidths.size()) {
      const bool isFirstWord = currentIndex == lineStart;
      int spacing = 0;
      if (!isFirstWord && continuesVec[currentIndex]) {
        // Attached and breakable-attached boundaries both use kerning when kept on one line.
        spacing =
            renderer.getKerning(fontId, lastCodepoint(wordAt(currentIndex - 1)), firstCodepoint(wordAt(currentIndex)),
                                getWordStyleAt(currentIndex - 1), blockStyle.characterSpacing);
      } else if (!isFirstWord && noSpaceBeforeVec[currentIndex]) {
        spacing = blockStyle.characterSpacing;
      } else if (!isFirstWord) {
        spacing =
            scaleSpace(renderer.getSpaceAdvance(fontId, lastCodepoint(wordAt(currentIndex - 1)),
                                                firstCodepoint(wordAt(currentIndex)), getWordStyleAt(currentIndex - 1)),
                       wordSpacingPercent);
      }
      const int candidateWidth = spacing + wordWidths[currentIndex];

      // Word fits on current line
      const int extraEndOffset = calculateRubyExtraEndOffset(lineStart, currentIndex + 1, renderer, fontId);
      if (lineWidth + candidateWidth <= effectivePageWidth) {
        lineWidth += candidateWidth;
        ++currentIndex;
        if (lineWidth + extraEndOffset <= effectivePageWidth &&
            (currentIndex == wordWidths.size() ||
             TokenBoundary::allowsBreak(continuesVec[currentIndex], noSpaceBeforeVec[currentIndex]))) {
          lastFittingBreak = currentIndex;
        }
        continue;
      }

      // Word would overflow — try to split based on hyphenation points
      const int availableWidth = effectivePageWidth - lineWidth - spacing;
      const bool allowFallbackBreaks = isFirstWord;  // Only for first word on line

      if (lineWidth + candidateWidth > effectivePageWidth && availableWidth > 0 &&
          (hyphenationEnabled || isFirstWord) &&
          hyphenateWordAtIndex(currentIndex, availableWidth, renderer, fontId, wordWidths, allowFallbackBreaks)) {
        // Prefix now fits; append it to this line and move to next line
        ++currentIndex;
        lastFittingBreak = currentIndex;
        break;
      }

      // Could not split: force at least one word per line to avoid infinite loop
      if (currentIndex == lineStart) {
        ++currentIndex;
      }
      break;
    }

    if (lastFittingBreak > lineStart) currentIndex = lastFittingBreak;

    // Don't break before a continuation word (e.g., orphaned "?" after "question").
    // Backtrack to the start of the continuation group so the whole group moves to the next line.
    while (currentIndex > lineStart + 1 && currentIndex < wordWidths.size() &&
           !TokenBoundary::allowsBreak(continuesVec[currentIndex], noSpaceBeforeVec[currentIndex])) {
      --currentIndex;
    }

    lineBreakIndices.push_back(currentIndex);
    isFirstLine = false;
  }

  return lineBreakIndices;
}

// Splits words[wordIndex] into prefix (adding a hyphen only when needed) and remainder when a legal breakpoint fits the
// available width.
bool ParsedText::hyphenateWordAtIndex(const size_t wordIndex, const int availableWidth, const GfxRenderer& renderer,
                                      const int fontId, std::vector<uint16_t>& wordWidths,
                                      const bool allowFallbackBreaks) {
  // Guard against invalid indices or zero available width before attempting to split.
  if (availableWidth <= 0 || wordIndex >= words.size()) {
    return false;
  }
  // Thai never enters codepoint fallback or inserted-hyphen generation, even
  // when a caller requests generic hyphenation.
  if (hasThaiTokens && thai::containsThai(wordAt(wordIndex))) {
    if (!allowFallbackBreaks) return false;
    const size_t oldSize = words.size();
    splitThaiGroup(wordIndex, wordIndex + 1, availableWidth, renderer, fontId, wordWidths);
    return words.size() != oldSize;
  }

  // Stable copy: Hyphenator and the prefix measurements below want std::string
  // semantics. Bounded by one word.
  const std::string word{wordAt(wordIndex)};  // brace-init: `word(` is an Arduino macro
  const auto style = getWordStyleAt(wordIndex);

  const uint8_t focusBoundary = wordFocusBoundary[wordIndex];

  // Collect candidate breakpoints (byte offsets and hyphen requirements). Focus emphasis is a byte
  // annotation, so the hyphenator sees the whole word and every legal break is reachable.
  // Hangul breaks come first so they win a tie against a hyphenated break at the same width.
  auto breakInfos = hangulLineEndBreaks(word);
  const auto hyphenBreaks = Hyphenator::breakOffsets(word, allowFallbackBreaks);
  breakInfos.insert(breakInfos.end(), hyphenBreaks.begin(), hyphenBreaks.end());
  if (breakInfos.empty()) {
    return false;
  }

  size_t chosenOffset = 0;
  int chosenWidth = -1;
  bool chosenNeedsHyphen = true;

  // Iterate over each legal breakpoint and retain the widest prefix that still fits.
  for (const auto& info : breakInfos) {
    const size_t offset = info.byteOffset;
    if (offset == 0 || offset >= word.size()) {
      continue;
    }

    const bool needsHyphen = info.requiresInsertedHyphen;
    const int prefixWidth =
        measureFocusWordWidth(renderer, wordFontId(wordIndex, fontId), word.substr(0, offset), style,
                              focusBoundaryBefore(focusBoundary, offset), blockStyle.characterSpacing,
                              wordSpacingPercent, thaiJustificationMetrics, needsHyphen);
    if (prefixWidth > availableWidth || prefixWidth <= chosenWidth) {
      continue;  // Skip if too wide or not an improvement
    }

    chosenWidth = prefixWidth;
    chosenOffset = offset;
    chosenNeedsHyphen = needsHyphen;
  }

  if (chosenWidth < 0) {
    // No hyphenation point produced a prefix that fits in the remaining space.
    return false;
  }

  uint32_t prefixLength = 0;
  const unsigned char* offsetPtr = reinterpret_cast<const unsigned char*>(word.data());
  const unsigned char* splitPtr = offsetPtr + chosenOffset;
  while (offsetPtr < splitPtr) {
    utf8NextCodepoint(&offsetPtr);
    prefixLength++;
  }
  const uint32_t remainderOffset = sourceOffsetAfter(visibleOffsetAt(wordIndex), prefixLength);

  // Split the word at the selected breakpoint. The prefix is materialized as a
  // fresh arena entry (with its visible hyphen, so it stays NUL-terminated);
  // the remainder aliases the original word's tail bytes and inherits the
  // original entry's release obligation via WordStore::suffix().
  // Stack buffer, not std::string: this runs mid-pagination, exactly when the
  // heap is under section-build pressure. The parser caps words at
  // MAX_WORD_SIZE (200) bytes; anything larger skips the split rather than
  // overflow (the word then breaks whole, as when no breakpoint fits).
  char prefixBuf[208];
  if (chosenOffset + 1 > sizeof(prefixBuf)) {
    return false;
  }
  memcpy(prefixBuf, word.data(), chosenOffset);
  size_t prefixLen = chosenOffset;
  if (chosenNeedsHyphen) {
    prefixBuf[prefixLen++] = '-';
  }
  WordStore::StoredWord prefixStored;
  if (!wordStore.append(prefixBuf, prefixLen, prefixStored)) {
    // OOM: skip the split; the word stays whole and the line breaks without it.
    return false;
  }
  const WordStore::StoredWord remainderStored = WordStore::suffix(words[wordIndex], chosenOffset);
  ensureTokenCapacity(1);
  words[wordIndex] = prefixStored;
  const auto storedStyle = static_cast<EpdFontFamily::Style>(style & ~EpdFontFamily::SMALL_CAPS);
  wordStyles[wordIndex] =
      static_cast<EpdFontFamily::Style>(storedStyle | (chosenNeedsHyphen ? TextBlock::DISCRETIONARY_HYPHEN_FLAG : 0));

  // Insert the remainder word (with matching style and continuation flag) directly after the prefix.
  words.insert(words.begin() + wordIndex + 1, remainderStored);
  wordStyles.insert(wordStyles.begin() + wordIndex + 1, storedStyle);
  insertVisibleOffset(wordIndex + 1, remainderOffset);
  // Emphasis follows the text across the split, so a break at or after the boundary leaves the
  // remainder fully regular.
  wordFocusBoundary.insert(wordFocusBoundary.begin() + wordIndex + 1, focusBoundaryAfter(focusBoundary, chosenOffset));
  wordLinkIds.insert(wordLinkIds.begin() + wordIndex + 1, wordLinkIds[wordIndex]);
  wordSizeSlots.insert(wordSizeSlots.begin() + wordIndex + 1, wordSizeSlots[wordIndex]);
  wordFocusBoundary[wordIndex] = focusBoundaryBefore(focusBoundary, chosenOffset);
  // Invariant: a boundary is always strictly inside its token, so an all-bold part carries BOLD in
  // its style with boundary 0 and nothing downstream special-cases boundary == size.
  // An inserted '-' counts as covered: measureFocusWordWidth() measured the
  // hyphen bold whenever the boundary spans the whole text before it, so the
  // rendered styling must match or justified spacing drifts by the bold/
  // regular hyphen advance delta.
  if (wordFocusBoundary[wordIndex] + (chosenNeedsHyphen ? 1u : 0u) >= words[wordIndex].len) {
    wordStyles[wordIndex] = static_cast<EpdFontFamily::Style>(wordStyles[wordIndex] | EpdFontFamily::BOLD);
    wordFocusBoundary[wordIndex] = 0;
  }
  if (wordIndex + 1 <= rubyTexts.size()) {
    rubyTexts.insert(rubyTexts.begin() + wordIndex + 1, "");
  }

  // Continuation flag handling after splitting a word into prefix + remainder.
  //
  // The prefix keeps the original word's continuation flag so that no-break-space groups
  // stay linked. The remainder always gets continues=false because it starts on the next
  // line and is not attached to the prefix.
  //
  // Example: "200&#xA0;Quadratkilometer" produces tokens:
  //   [0] "200"               continues=false
  //   [1] " "                 continues=true
  //   [2] "Quadratkilometer"  continues=true   <-- the word being split
  //
  // After splitting "Quadratkilometer" at "Quadrat-" / "kilometer":
  //   [0] "200"         continues=false
  //   [1] " "           continues=true
  //   [2] "Quadrat-"    continues=true   (KEPT — still attached to the no-break group)
  //   [3] "kilometer"   continues=false  (NEW — starts fresh on the next line)
  //
  // This lets the backtracking loop keep the entire prefix group ("200 Quadrat-") on one
  // line, while "kilometer" moves to the next line.
  // wordContinues[wordIndex] is intentionally left unchanged — the prefix keeps its original attachment.
  wordContinues.insert(wordContinues.begin() + wordIndex + 1, false);
  wordNoSpaceBefore.insert(wordNoSpaceBefore.begin() + wordIndex + 1, false);
  if (hasThaiTokens) {
    wordBreakRanks.insert(wordBreakRanks.begin() + wordIndex + 1, rankForBoundary(false, false, style));
    wordThaiAnalyzed[wordIndex] = false;
    wordThaiAnalyzed.insert(wordThaiAnalyzed.begin() + wordIndex + 1, false);
  }

  // Update cached widths to reflect the new prefix/remainder pairing.
  wordWidths[wordIndex] = static_cast<uint16_t>(chosenWidth);
  const uint16_t remainderWidth = measureFocusWordWidth(
      renderer, wordFontId(wordIndex, fontId), wordStore.view(remainderStored), style, wordFocusBoundary[wordIndex + 1],
      blockStyle.characterSpacing, wordSpacingPercent, thaiJustificationMetrics);
  wordWidths.insert(wordWidths.begin() + wordIndex + 1, remainderWidth);
  return true;
}

void ParsedText::extractLine(const size_t breakIndex, const int pageWidth, const std::vector<uint16_t>& wordWidths,
                             const std::vector<bool>& continuesVec, const std::vector<bool>& noSpaceBeforeVec,
                             const std::vector<size_t>& lineBreakIndices,
                             const std::function<void(std::unique_ptr<TextBlock>, uint32_t)>& processLine,
                             const GfxRenderer& renderer, const int fontId, std::span<uint16_t> thaiGapCounts,
                             std::span<uint16_t> thaiBudgets) {
  const size_t lineBreak = lineBreakIndices[breakIndex];
  size_t lastBreakAt = breakIndex > 0 ? lineBreakIndices[breakIndex - 1] : 0;
  // A no-break space carried across a soft wrap must not indent the next line.
  if (breakIndex > 0 || paragraphStartEmitted) {
    while (lastBreakAt + 1 < lineBreak && continuesVec[lastBreakAt] && wordAt(lastBreakAt) == " ") {
      ++lastBreakAt;
    }
  }
  const size_t lineWordCount = lineBreak - lastBreakAt;
  if (!thaiBudgets.empty()) {
    thaiGapCounts = thaiGapCounts.first(lineWordCount);
    thaiBudgets = thaiBudgets.first(lineWordCount);
    std::fill(thaiGapCounts.begin(), thaiGapCounts.end(), 0);
    std::fill(thaiBudgets.begin(), thaiBudgets.end(), 0);
  }
  const uint32_t lineVisibleOffset = visibleOffsetAt(lastBreakAt);

  const int firstLineIndent = resolveFirstLineIndent(breakIndex == 0, renderer, fontId);

  std::vector<std::string> lineRubyTexts;
  if (!rubyTexts.empty() && lastBreakAt < rubyTexts.size()) {
    lineRubyTexts.resize(lineWordCount);
    const size_t copyCount = std::min(lineBreak, rubyTexts.size()) - lastBreakAt;
    std::copy(rubyTexts.begin() + lastBreakAt, rubyTexts.begin() + lastBreakAt + copyCount, lineRubyTexts.begin());
  }

  const int extraStartOffset = calculateRubyExtraStartOffset(lastBreakAt, lineBreak, renderer, fontId);
  const int extraEndOffset = calculateRubyExtraEndOffset(lastBreakAt, lineBreak, renderer, fontId);

  std::vector<std::string> lineWords;
  lineWords.reserve(lineWordCount);
  std::vector<EpdFontFamily::Style> lineWordStyles;
  lineWordStyles.reserve(lineWordCount);

  for (size_t i = 0; i < lineWordCount; ++i) {
    // Copy out of the arena: TextBlock construction and bidi reorder below
    // want owning strings. Bounded by one line; the arena bytes are released
    // by the consumed-prefix pass in layoutAndExtractLines.
    std::string word{wordAt(lastBreakAt + i)};  // brace-init: `word(` is an Arduino macro
    if (containsSoftHyphen(word)) {
      stripSoftHyphensInPlace(word);
    }
    lineWords.push_back(std::move(word));
    // TextBlock keeps small caps with its word fonts (see attachWordFonts).
    lineWordStyles.push_back(
        static_cast<EpdFontFamily::Style>(getWordStyleAt(lastBreakAt + i) & ~EpdFontFamily::SMALL_CAPS));
  }

  // Calculate total word width for this line, count actual word gaps,
  // and accumulate total natural gap widths (including space kerning adjustments).
  int lineWordWidthSum = 0;
  size_t actualGapCount = 0;
  int totalNaturalGaps = 0;

  for (size_t wordIdx = 0; wordIdx < lineWordCount; wordIdx++) {
    lineWordWidthSum += wordWidths[lastBreakAt + wordIdx];
    if (wordIdx == 0) continue;
    const size_t boundaryIdx = lastBreakAt + wordIdx;
    const bool isStretchableSpace =
        lineWords[wordIdx] == " " && wordIdx + 1 < lineWordCount && continuesVec[boundaryIdx + 1];
    if (TokenBoundary::isJustifiableGap(continuesVec[boundaryIdx], isStretchableSpace)) {
      actualGapCount++;
    }
    if (continuesVec[boundaryIdx]) {
      totalNaturalGaps +=
          renderer.getKerning(fontId, lastCodepoint(lineWords[wordIdx - 1]), firstCodepoint(lineWords[wordIdx]),
                              lineWordStyles[wordIdx - 1], blockStyle.characterSpacing);
    } else if (noSpaceBeforeVec[boundaryIdx]) {
      totalNaturalGaps += blockStyle.characterSpacing;
    } else {
      totalNaturalGaps +=
          scaleSpace(renderer.getSpaceAdvance(fontId, lastCodepoint(lineWords[wordIdx - 1]),
                                              firstCodepoint(lineWords[wordIdx]), lineWordStyles[wordIdx - 1]),
                     wordSpacingPercent);
    }
  }

  // Calculate spacing (account for indent reducing effective page width on first line)
  const int effectivePageWidth = pageWidth - firstLineIndent;
  const bool isLastLine = lineBreak == words.size();

  // For RTL, implicit/default Left alignment becomes Right alignment.
  // Explicit text-align:left must remain left for CSS correctness.
  const CssTextAlign effectiveAlignment =
      (blockStyle.isRtl && !blockStyle.textAlignDefined && blockStyle.alignment == CssTextAlign::Left)
          ? CssTextAlign::Right
          : (blockStyle.alignment == CssTextAlign::ThaiJustify ? CssTextAlign::Justify : blockStyle.alignment);

  // For justified text, compute per-gap extra to distribute remaining space evenly.
  // extraEndOffset reserves space for any ruby group at the right edge of the line.
  const int spareSpace = effectivePageWidth - extraStartOffset - extraEndOffset - lineWordWidthSum - totalNaturalGaps;
  const int justifyExtra = (effectiveAlignment == CssTextAlign::Justify && !isLastLine)
                               ? computeJustifyExtra(spareSpace, actualGapCount)
                               : 0;

  // BiDi processing: reorder words with UAX#9 in full-line context.
  visualOrderScratch.clear();
  visualOrderScratch.reserve(lineWordCount);
  // Skip expensive visual-order resolution for pure LTR paragraphs that have no RTL words.
  const bool shouldResolveVisualOrder = blockStyle.isRtl || hasRtlWord;
  const bool willReorder =
      shouldResolveVisualOrder && BidiUtils::computeVisualWordOrder(lineWords, blockStyle.isRtl, visualOrderScratch);

  std::vector<int16_t> lineXPos;
  lineXPos.reserve(lineWordCount);
#ifdef THAI_RENDER_PROBE
  TextBlock::ThaiDistributionProbe probeThaiDistribution;
#endif

  // Count and assign in physical left-to-right order without changing token identity.
  // A Thai-bearing paragraph never falls back to unlimited spacing on a non-final line.
  const auto positionThaiLine = [&](const std::vector<std::string>& text,
                                    const std::vector<EpdFontFamily::Style>& styles) {
    if (!thaiJustificationMetrics || isLastLine || thaiBudgets.empty()) return false;
    const bool reverse = blockStyle.isRtl && !willReorder;
    const auto physicalIndex = [&](size_t p) { return reverse ? lineWordCount - 1 - p : p; };
    const auto logicalIndex = [&](size_t i) { return lastBreakAt + (willReorder ? visualOrderScratch[i] : i); };
    const auto continues = [&](size_t i) {
      return willReorder ? reorderedContinuesScratch[i] : continuesVec[lastBreakAt + i];
    };
    const auto noSpace = [&](size_t i) {
      return willReorder ? reorderedNoSpaceBeforeScratch[i] : noSpaceBeforeVec[lastBreakAt + i];
    };
    const auto width = [&](size_t i) { return wordWidths[logicalIndex(i)]; };
    const auto rubyInternal = [&](size_t left, size_t right) {
      const size_t a = logicalIndex(left), b = logicalIndex(right);
      return (b == a + 1 && (wordStyles[b] & EpdFontFamily::RUBY_CONTINUE)) ||
             (a == b + 1 && (wordStyles[a] & EpdFontFamily::RUBY_CONTINUE));
    };
    const auto eligibleEndpoint = [&](size_t i, bool first) {
      const std::string_view value = text[i];
      size_t offset = 0;
      thai::Cluster cluster{}, endpoint{};
      bool found = false;
      while (thai::nextCluster(value, offset, cluster, true)) {
        endpoint = cluster;
        found = true;
        if (first) break;
      }
      return found && thai::isJustifiableLetterCluster(value, endpoint);
    };
    const auto ordinarySlot = [&](size_t left, size_t right) {
      if (rubyInternal(left, right)) return false;
      const size_t i = std::min(left, right), next = i + 1;
      // NBSP is an attached literal space: its existing stretch belongs after
      // the space, not both of its attachment edges.
      if (continues(next)) return i > 0 && text[i] == " " && continues(i);
      return true;
    };
    const auto thaiSlot = [&](size_t left, size_t right) {
      const size_t a = logicalIndex(left), b = logicalIndex(right);
      return !rubyInternal(left, right) && b == a + 1 && hasThaiTokens && wordThaiAnalyzed[a] && wordThaiAnalyzed[b] &&
             wordBreakRanks[b] != thai::BreakKind::Space && eligibleEndpoint(left, false) &&
             eligibleEndpoint(right, true);
    };
    const auto naturalGap = [&](size_t left, size_t right) {
      const size_t i = std::min(left, right), next = i + 1;
      if (continues(next)) {
        return renderer.getKerning(fontId, lastCodepoint(text[i]), firstCodepoint(text[next]), styles[i],
                                   blockStyle.characterSpacing);
      }
      if (noSpace(next)) return static_cast<int>(blockStyle.characterSpacing);
      return scaleSpace(renderer.getSpaceAdvance(fontId, lastCodepoint(text[i]), firstCodepoint(text[next]), styles[i]),
                        wordSpacingPercent);
    };

    // Reuse the budget scratch for per-token limits until the final placement pass.
    // No per-cluster allocation is needed, even for a long dictionary token.
    int32_t naturalWidth = willReorder ? 0 : lineWordWidthSum + totalNaturalGaps;
    for (size_t p = 0; p < lineWordCount; ++p) {
      const size_t i = physicalIndex(p), logical = logicalIndex(i);
      const bool atomic = wordFocusBoundary[logical] != 0 || (wordStyles[logical] & EpdFontFamily::RUBY_CONTINUE) ||
                          (logical < rubyTexts.size() && !rubyTexts[logical].empty());
      const int tokenFont = wordFontId(logical, fontId);
      const size_t count = atomic ? 0 : renderer.countThaiJustificationGaps(tokenFont, text[i].c_str(), styles[i]);
      if (count > std::numeric_limits<uint16_t>::max()) {
        LOG_ERR("PTX", "Thai justification gap count overflow");
        droppedWords = true;
        return false;
      }
      thaiGapCounts[i] = static_cast<uint16_t>(count);
      thaiBudgets[i] = static_cast<uint16_t>(
          std::clamp(renderer.getThaiJustificationGapLimit(tokenFont, text[i].c_str(), styles[i]), 0, 65535));
      if (willReorder) {
        naturalWidth += width(i);
        if (p + 1 < lineWordCount) naturalWidth += naturalGap(i, physicalIndex(p + 1));
      }
    }
#ifdef THAI_RENDER_PROBE
    const uint32_t spaceWeight = probeThaiSpaceWeight;
#else
    constexpr uint32_t spaceWeight = 4;
#endif
    struct Edge {
      uint32_t limit;
      uint32_t weight;
      bool space;
      bool thai;
    };
    const auto edgeAt = [&](size_t left, size_t right) -> Edge {
      if (ordinarySlot(left, right)) {
        const size_t i = std::min(left, right), next = i + 1;
        if (continues(next) || !noSpace(next)) {
          const int rawSpace = continues(next) ? renderer.getSpaceWidth(fontId, styles[i])
                                               : renderer.getSpaceAdvance(fontId, lastCodepoint(text[i]),
                                                                          firstCodepoint(text[next]), styles[i]);
          return {static_cast<uint32_t>(std::max(0, rawSpace) / 2), spaceWeight, true, false};
        }
        // Existing CJK boundaries remain usable, but cannot absorb unlimited slack.
        return {std::min(thaiBudgets[left], thaiBudgets[right]), 1, false, false};
      }
      if (thaiSlot(left, right)) {
        return {std::min(thaiBudgets[left], thaiBudgets[right]), 1, false, true};
      }
      return {0, 1, false, false};
    };
    const auto visitOpportunities = [&](const auto& visit) {
      for (size_t p = 0; p < lineWordCount; ++p) {
        const size_t i = physicalIndex(p);
        visit(thaiGapCounts[i], thaiBudgets[i], 1u);
        if (p + 1 < lineWordCount) {
          const auto edge = edgeAt(i, physicalIndex(p + 1));
          visit(1u, edge.limit, edge.weight);
        }
      }
    };
    uint64_t capacity = 0;
    uint32_t maxLevel = 0;
    visitOpportunities([&](uint32_t count, uint32_t limit, uint32_t weight) {
      capacity += static_cast<uint64_t>(count) * limit;
      if (count) maxLevel = std::max(maxLevel, limit * (spaceWeight / weight));
    });
    const int32_t spare = effectivePageWidth - extraStartOffset - extraEndOffset - naturalWidth;
    const uint32_t allocated = static_cast<uint32_t>(std::min<uint64_t>(std::max<int32_t>(0, spare), capacity));

    // Integer water filling: 1/spaceWeight-pixel levels make the weights and every
    // integer cap exact breakpoints. Binary search is bounded by the font/space
    // limits, not by spare pixels or the number of clusters.
    const uint64_t target = static_cast<uint64_t>(allocated) * spaceWeight;
    const auto usedAt = [&](uint32_t level) {
      uint64_t used = 0;
      visitOpportunities([&](uint32_t count, uint32_t limit, uint32_t weight) {
        used += static_cast<uint64_t>(count) * std::min(limit * spaceWeight, level * weight);
      });
      return used;
    };
    uint32_t low = 0, high = maxLevel;
    while (low < high) {
      const uint32_t mid = low + (high - low + 1) / 2;
      if (usedAt(mid) <= target)
        low = mid;
      else
        high = mid - 1;
    }
    const uint64_t remainder = target - usedAt(low);
    uint64_t activeWeight = 0;
    visitOpportunities([&](uint32_t count, uint32_t limit, uint32_t weight) {
      if (low * weight < limit * spaceWeight) activeWeight += static_cast<uint64_t>(count) * weight;
    });
    const uint64_t denominator = spaceWeight * std::max<uint64_t>(1, activeWeight);
    uint64_t cumulative = 0, previous = 0;
    const auto allocate = [&](uint32_t count, uint32_t limit, uint32_t weight) {
      const uint32_t base = std::min(limit * spaceWeight, low * weight);
      const uint64_t fraction = base < limit * spaceWeight ? remainder * weight : 0;
      cumulative += static_cast<uint64_t>(count) * (base * std::max<uint64_t>(1, activeWeight) + fraction);
      const uint64_t rounded = cumulative / denominator;
      const uint32_t extra = static_cast<uint32_t>(rounded - previous);
      previous = rounded;
      return extra;
    };
#ifdef THAI_RENDER_PROBE
    probeThaiDistribution.handled = true;
    probeThaiDistribution.naturalWidth = naturalWidth;
    probeThaiDistribution.availableWidth = effectivePageWidth - extraStartOffset - extraEndOffset;
    probeThaiDistribution.allocated = allocated;
    probeThaiDistribution.gaps.reserve(lineWordCount - 1);
    for (size_t p = 0; p < lineWordCount; ++p) {
      const size_t i = physicalIndex(p);
      probeThaiDistribution.thaiCapacity += static_cast<uint32_t>(thaiGapCounts[i]) * thaiBudgets[i];
      if (p + 1 < lineWordCount) {
        const auto edge = edgeAt(i, physicalIndex(p + 1));
        if (edge.space)
          probeThaiDistribution.spaceCapacity += edge.limit;
        else if (edge.thai)
          probeThaiDistribution.thaiCapacity += edge.limit;
        else
          probeThaiDistribution.otherCapacity += edge.limit;
      }
    }
#endif
    lineXPos.resize(lineWordCount);
    int32_t xpos = blockStyle.isRtl
                       ? effectivePageWidth - extraEndOffset - naturalWidth - static_cast<int32_t>(allocated)
                       : firstLineIndent + extraStartOffset;
    for (size_t p = 0; p < lineWordCount; ++p) {
      const size_t i = physicalIndex(p);
      // Read both limits before replacing this token's scratch limit with its budget.
      const auto edge = p + 1 < lineWordCount ? edgeAt(i, physicalIndex(p + 1)) : Edge{0, 1, false, false};
      const uint32_t budget = allocate(thaiGapCounts[i], thaiBudgets[i], 1);
      if (budget > std::numeric_limits<uint16_t>::max()) {
        LOG_ERR("PTX", "Thai justification budget overflow");
        droppedWords = true;
        return false;
      }
      thaiBudgets[i] = static_cast<uint16_t>(budget);
      lineXPos[i] = static_cast<int16_t>(xpos);
      xpos += width(i) + budget;
      if (p + 1 < lineWordCount) {
        const size_t next = physicalIndex(p + 1);
        const int natural = naturalGap(i, next);
        const uint32_t extra = allocate(1, edge.limit, edge.weight);
        xpos += natural + extra;
#ifdef THAI_RENDER_PROBE
        probeThaiDistribution.gaps.push_back({static_cast<uint16_t>(i), static_cast<uint16_t>(next), natural,
                                              static_cast<int>(extra), static_cast<int>(edge.limit), edge.space,
                                              static_cast<int>(width(i) + budget)});
#endif
      }
    }
    return true;
  };

  if (willReorder) {
    reorderedWordsScratch.clear();
    reorderedStylesScratch.clear();
    reorderedWidthsScratch.clear();
    reorderedContinuesScratch.clear();
    reorderedNoSpaceBeforeScratch.clear();
    reorderedFocusBoundaryScratch.clear();
    reorderedWordsScratch.reserve(visualOrderScratch.size());
    reorderedStylesScratch.reserve(visualOrderScratch.size());
    reorderedWidthsScratch.reserve(visualOrderScratch.size());
    reorderedContinuesScratch.reserve(visualOrderScratch.size());
    reorderedNoSpaceBeforeScratch.reserve(visualOrderScratch.size());
    reorderedFocusBoundaryScratch.reserve(visualOrderScratch.size());

    for (size_t i = 0; i < visualOrderScratch.size(); ++i) {
      const uint16_t src = visualOrderScratch[i];
      reorderedWordsScratch.push_back(std::move(lineWords[src]));
      reorderedStylesScratch.push_back(lineWordStyles[src]);
      reorderedWidthsScratch.push_back(wordWidths[lastBreakAt + src]);
      reorderedFocusBoundaryScratch.push_back(wordFocusBoundary[lastBreakAt + src]);

      // Continuation means "no break/gap between two adjacent logical tokens".
      // After visual reordering (common in RTL), an adjacent logical pair can appear
      // as either (prev -> curr) or (curr -> prev) in visual order; preserve both.
      bool continues = false;
      if (i > 0) {
        const size_t prevSrc = visualOrderScratch[i - 1];
        const size_t currSrc = src;
        const bool forwardAdjacent = currSrc == prevSrc + 1;
        const bool reverseAdjacent = prevSrc == currSrc + 1;

        if (forwardAdjacent && continuesVec[lastBreakAt + currSrc]) {
          continues = true;
        } else if (reverseAdjacent && continuesVec[lastBreakAt + prevSrc]) {
          continues = true;
        }
      }
      reorderedContinuesScratch.push_back(continues);
      reorderedNoSpaceBeforeScratch.push_back(!continues && noSpaceBeforeVec[lastBreakAt + src]);
    }
    const bool thaiPositioned = positionThaiLine(reorderedWordsScratch, reorderedStylesScratch);
    if (droppedWords) return;
    if (!thaiPositioned) {
      int reorderedWordWidthSum = 0;
      size_t reorderedGapCount = 0;
      int reorderedNaturalGaps = 0;
      for (size_t wordIdx = 0; wordIdx < reorderedWidthsScratch.size(); wordIdx++) {
        reorderedWordWidthSum += reorderedWidthsScratch[wordIdx];
        if (wordIdx > 0 && reorderedNoSpaceBeforeScratch[wordIdx]) {
          // Unicode break opportunity with no inserted Latin-style space. It is still
          // a stretchable gap for justified CJK/Korean text.
          reorderedGapCount++;
          reorderedNaturalGaps += blockStyle.characterSpacing;
        } else if (wordIdx > 0 && !reorderedContinuesScratch[wordIdx]) {
          reorderedGapCount++;
          reorderedNaturalGaps +=
              scaleSpace(renderer.getSpaceAdvance(fontId, lastCodepoint(reorderedWordsScratch[wordIdx - 1]),
                                                  firstCodepoint(reorderedWordsScratch[wordIdx]),
                                                  reorderedStylesScratch[wordIdx - 1]),
                         wordSpacingPercent);
        } else if (wordIdx > 0 && reorderedContinuesScratch[wordIdx]) {
          if (reorderedWordsScratch[wordIdx] == " " && wordIdx + 1 < reorderedWidthsScratch.size() &&
              reorderedContinuesScratch[wordIdx + 1]) {
            reorderedGapCount++;
          }
          reorderedNaturalGaps += renderer.getKerning(fontId, lastCodepoint(reorderedWordsScratch[wordIdx - 1]),
                                                      firstCodepoint(reorderedWordsScratch[wordIdx]),
                                                      reorderedStylesScratch[wordIdx - 1], blockStyle.characterSpacing);
        }
      }

      const int reorderedSpare =
          effectivePageWidth - extraStartOffset - extraEndOffset - reorderedWordWidthSum - reorderedNaturalGaps;
      const int reorderedJustifyExtra = (effectiveAlignment == CssTextAlign::Justify && !isLastLine)
                                            ? computeJustifyExtra(reorderedSpare, reorderedGapCount)
                                            : 0;

      const int justifyContribution = (effectiveAlignment == CssTextAlign::Justify && !isLastLine)
                                          ? reorderedJustifyExtra * static_cast<int>(reorderedGapCount)
                                          : 0;
      const int contentWidth = reorderedWordWidthSum + reorderedNaturalGaps + justifyContribution;

      int xpos = 0;
      if (blockStyle.isRtl) {
        if (effectiveAlignment == CssTextAlign::Right || effectiveAlignment == CssTextAlign::Justify) {
          xpos = effectivePageWidth - contentWidth;
        } else if (effectiveAlignment == CssTextAlign::Center) {
          xpos = (effectivePageWidth - contentWidth) / 2;
        }
      } else {
        xpos = firstLineIndent;
        if (effectiveAlignment == CssTextAlign::Right) {
          xpos = effectivePageWidth - contentWidth;
        } else if (effectiveAlignment == CssTextAlign::Center) {
          xpos = (effectivePageWidth - contentWidth) / 2;
        }
      }

      for (size_t wordIdx = 0; wordIdx < reorderedWidthsScratch.size(); wordIdx++) {
        lineXPos.push_back(static_cast<int16_t>(xpos));
        xpos += reorderedWidthsScratch[wordIdx];

        const bool nextIsContinuation =
            wordIdx + 1 < reorderedWidthsScratch.size() && reorderedContinuesScratch[wordIdx + 1];
        if (nextIsContinuation) {
          int advance = renderer.getKerning(fontId, lastCodepoint(reorderedWordsScratch[wordIdx]),
                                            firstCodepoint(reorderedWordsScratch[wordIdx + 1]),
                                            reorderedStylesScratch[wordIdx], blockStyle.characterSpacing);
          // wordIdx > 0 mirrors the gap accounting above (which skips index 0): a leading
          // no-break space must not receive justifyExtra, or the line over-stretches by one
          // gap and the last word is pushed past the right margin (issue #2185).
          if (wordIdx > 0 && reorderedWordsScratch[wordIdx] == " " && reorderedContinuesScratch[wordIdx] &&
              effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
            advance += reorderedJustifyExtra;
          }
          xpos += advance;
        } else if (wordIdx + 1 < reorderedWidthsScratch.size()) {
          const bool nextNoSpace = reorderedNoSpaceBeforeScratch[wordIdx + 1];
          int gap = nextNoSpace
                        ? blockStyle.characterSpacing
                        : scaleSpace(renderer.getSpaceAdvance(fontId, lastCodepoint(reorderedWordsScratch[wordIdx]),
                                                              firstCodepoint(reorderedWordsScratch[wordIdx + 1]),
                                                              reorderedStylesScratch[wordIdx]),
                                     wordSpacingPercent);
          if (effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
            gap += reorderedJustifyExtra;
          }
          xpos += gap;
        }
      }
    }

    lineWords.swap(reorderedWordsScratch);
    lineWordStyles.swap(reorderedStylesScratch);
  } else {
    const bool thaiPositioned = positionThaiLine(lineWords, lineWordStyles);
    if (droppedWords) return;
    if (!thaiPositioned) {
      // Standard LTR/RTL positioning loop when no visual reordering is needed
      if (blockStyle.isRtl) {
        // RTL: position words from right to left
        int xpos = effectivePageWidth;
        if (effectiveAlignment == CssTextAlign::Left) {
          // Explicit left alignment in RTL context
          xpos = lineWordWidthSum + totalNaturalGaps;
        } else if (effectiveAlignment == CssTextAlign::Center) {
          xpos = (effectivePageWidth + lineWordWidthSum + totalNaturalGaps) / 2;
        }
        // For Right and Justify, start from right edge (xpos = effectivePageWidth)

        for (size_t wordIdx = 0; wordIdx < lineWordCount; wordIdx++) {
          xpos -= wordWidths[lastBreakAt + wordIdx];
          lineXPos.push_back(static_cast<int16_t>(xpos));

          const bool nextIsContinuation = wordIdx + 1 < lineWordCount && continuesVec[lastBreakAt + wordIdx + 1];
          if (nextIsContinuation) {
            // Cross-boundary kerning for continuation words
            int advance =
                renderer.getKerning(fontId, lastCodepoint(lineWords[wordIdx]), firstCodepoint(lineWords[wordIdx + 1]),
                                    lineWordStyles[wordIdx], blockStyle.characterSpacing);
            // wordIdx > 0: see the LTR branch — a leading no-break space is not a justifiable gap.
            if (wordIdx > 0 && lineWords[wordIdx] == " " && continuesVec[lastBreakAt + wordIdx] &&
                effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
              advance += justifyExtra;
            }
            xpos -= advance;
          } else {
            int gap = 0;
            bool nextNoSpace = false;
            if (wordIdx + 1 < lineWordCount) {
              nextNoSpace = noSpaceBeforeVec[lastBreakAt + wordIdx + 1];
              gap = nextNoSpace ? blockStyle.characterSpacing
                                : scaleSpace(renderer.getSpaceAdvance(fontId, lastCodepoint(lineWords[wordIdx]),
                                                                      firstCodepoint(lineWords[wordIdx + 1]),
                                                                      lineWordStyles[wordIdx]),
                                             wordSpacingPercent);
            }
            if (wordIdx + 1 < lineWordCount && effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
              gap += justifyExtra;
            }
            xpos -= gap;
          }
        }
      } else {
        // LTR: position words from left to right
        int xpos = firstLineIndent + extraStartOffset;
        if (effectiveAlignment == CssTextAlign::Right) {
          xpos = effectivePageWidth - lineWordWidthSum - totalNaturalGaps;
        } else if (effectiveAlignment == CssTextAlign::Center) {
          xpos = (effectivePageWidth - lineWordWidthSum - totalNaturalGaps) / 2;
        }

        for (size_t wordIdx = 0; wordIdx < lineWordCount; wordIdx++) {
          lineXPos.push_back(static_cast<int16_t>(xpos));

          const bool nextIsContinuation = wordIdx + 1 < lineWordCount && continuesVec[lastBreakAt + wordIdx + 1];
          if (nextIsContinuation) {
            int advance = wordWidths[lastBreakAt + wordIdx];
            advance +=
                renderer.getKerning(fontId, lastCodepoint(lineWords[wordIdx]), firstCodepoint(lineWords[wordIdx + 1]),
                                    lineWordStyles[wordIdx], blockStyle.characterSpacing);
            // wordIdx > 0 mirrors the gap accounting above (which skips index 0): a leading
            // no-break space must not receive justifyExtra, or the line over-stretches by one
            // gap and the last word is pushed past the right margin (issue #2185).
            if (wordIdx > 0 && lineWords[wordIdx] == " " && continuesVec[lastBreakAt + wordIdx] &&
                effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
              advance += justifyExtra;
            }
            xpos += advance;
          } else {
            int gap = 0;
            bool nextNoSpace = false;
            if (wordIdx + 1 < lineWordCount) {
              nextNoSpace = noSpaceBeforeVec[lastBreakAt + wordIdx + 1];
              gap = nextNoSpace ? blockStyle.characterSpacing
                                : scaleSpace(renderer.getSpaceAdvance(fontId, lastCodepoint(lineWords[wordIdx]),
                                                                      firstCodepoint(lineWords[wordIdx + 1]),
                                                                      lineWordStyles[wordIdx]),
                                             wordSpacingPercent);
            }
            if (wordIdx + 1 < lineWordCount && effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
              gap += justifyExtra;
            }
            xpos += wordWidths[lastBreakAt + wordIdx] + gap;
          }
        }
      }
    }
  }

  if (willReorder && thaiJustificationMetrics) {
    for (size_t i = 0; i < lineWordCount; ++i) {
      const size_t logical = lastBreakAt + visualOrderScratch[i];
      lineRubyTexts[i] = logical < rubyTexts.size() ? rubyTexts[logical] : std::string();
    }
  }

  const auto focusBoundaryAt = [&](const size_t idx) {
    return willReorder ? reorderedFocusBoundaryScratch[idx] : wordFocusBoundary[lastBreakAt + idx];
  };

  std::vector<TextBlock::LinkSpan> lineLinks;
  std::vector<uint8_t> lineLinkIdsSeen;
  for (size_t i = 0; i < lineWordCount; i++) {
    const uint8_t linkId = wordLinkIds[lastBreakAt + (willReorder ? visualOrderScratch[i] : i)];
    if (linkId == 0 || linkId > linkTargets.size()) continue;

    size_t spanIndex = 0;
    while (spanIndex < lineLinkIdsSeen.size() && lineLinkIdsSeen[spanIndex] != linkId) spanIndex++;
    int width = willReorder ? reorderedWidthsScratch[i] : wordWidths[lastBreakAt + i];
    if (!thaiBudgets.empty()) width += thaiBudgets[i];
    const int right = lineXPos[i] + width;
    const int topLift =
        (lineWordStyles[i] & EpdFontFamily::SUP) != 0 ? renderer.getFontAscenderSize(fontId) * 2 / 5 : 0;

    if (spanIndex == lineLinkIdsSeen.size()) {
      lineLinks.emplace_back();
      auto& span = lineLinks.back();
      strncpy(span.href, linkTargets[linkId - 1].c_str(), sizeof(span.href) - 1);
      span.href[sizeof(span.href) - 1] = '\0';
      span.x = lineXPos[i];
      span.width = static_cast<int16_t>(width);
      span.topLift = static_cast<int16_t>(topLift);
      lineLinkIdsSeen.push_back(linkId);
    } else {
      auto& span = lineLinks[spanIndex];
      const int left = std::min<int>(span.x, lineXPos[i]);
      const int mergedRight = std::max<int>(span.x + span.width, right);
      span.x = static_cast<int16_t>(left);
      span.width = static_cast<int16_t>(mergedRight - left);
      span.topLift = std::max<int16_t>(span.topLift, static_cast<int16_t>(topLift));
    }
  }

  // Complex-script words keep the form they were measured in (shaped, via
  // this layout's shaping memo) in the page cache, so page turns draw exactly
  // that without shaping. Empty when the line has none. A form that does not
  // fill the word's measured width (this pass shaped differently, e.g. the
  // memo was full and memory ran short; or ruby widened the slot) is dropped,
  // and the word resolves when drawn.
  std::vector<std::string> lineDisplay;
  for (size_t i = 0; hasComplexWord && i < lineWordCount; i++) {
    if (!ComplexShaper::containsComplexScript(lineWords[i].c_str())) continue;
    if (lineDisplay.empty()) lineDisplay.resize(lineWordCount);
    std::string& form = lineDisplay[i];
    // The font and style layout measured the word in.
    const size_t logical = lastBreakAt + (willReorder ? visualOrderScratch[i] : i);
    const int wordFont = wordFontId(logical, fontId);
    const EpdFontFamily::Style wordStyle = getWordStyleAt(logical);
    if (!renderer.resolveForDisplay(wordFont, lineWords[i].c_str(), wordStyle, form)) continue;
    const int measured = willReorder ? reorderedWidthsScratch[i] : wordWidths[lastBreakAt + i];
    const int formWidth = renderer.getTextAdvanceX(
        wordFont, GfxRenderer::LaidOutText{lineWords[i].c_str(), form.c_str()}, wordStyle, blockStyle.characterSpacing);
    if (formWidth != measured) {
      LOG_DBG("PTX", "Display form measures %d px, layout %d px: resolved when drawn", formWidth, measured);
      form.clear();
    }
  }

  // Lines mixing sizes or using small caps carry per-word fonts; slots resolving to the block
  // font collapse to 0.
  const auto attachWordFonts = [&](TextBlock& block) {
    int32_t fonts[TextBlock::MAX_WORD_FONTS] = {};
    uint8_t slots[128];
    if (lineWordCount > sizeof(slots)) return true;  // pathological line: keep the block font
    bool mixed = false;
    for (size_t i = 0; i < lineWordCount; ++i) {
      const size_t logical = lastBreakAt + (willReorder ? visualOrderScratch[i] : i);
      const int wordFont = wordFontId(logical, fontId);
      uint8_t slot = 0;
      if (wordFont != fontId) {
        for (slot = 1; slot <= TextBlock::MAX_WORD_FONTS; ++slot) {
          if (fonts[slot - 1] == wordFont || fonts[slot - 1] == 0) break;
        }
        if (slot > TextBlock::MAX_WORD_FONTS) slot = 0;
        if (slot > 0) fonts[slot - 1] = wordFont;
      }
      slots[i] = static_cast<uint8_t>(slot | (wordSizeSlots[logical] & TextBlock::SMALL_CAPS_SLOT_FLAG));
      mixed = mixed || slots[i] != 0;
    }
    return !mixed || block.setWordFonts(slots, fonts);
  };

  // Fast path: no word on this line carries focus emphasis, so pass empty boundary/splitX
  // vectors. TextBlock pays zero per-word RAM cost for these annotations when they are empty.
  bool lineHasFocusSplit = false;
  for (size_t i = 0; i < lineWordCount; i++) {
    if (focusBoundaryAt(i) != 0) {
      lineHasFocusSplit = true;
      break;
    }
  }

  // Preserve source coordinates through visual reordering and discretionary hyphens.
  std::vector<TextBlock::SourceRange> sourceRanges;
  sourceRanges.reserve(lineWordCount);
  uint16_t paragraphStartWord = UINT16_MAX;
  for (size_t i = 0; i < lineWordCount; ++i) {
    const size_t logical = lastBreakAt + (willReorder ? visualOrderScratch[i] : i);
    if (!paragraphStartEmitted && logical == 0) paragraphStartWord = static_cast<uint16_t>(i);
    const uint32_t start = visibleOffsetAt(logical);
    const bool discretionaryHyphen = (wordStyles[logical] & TextBlock::DISCRETIONARY_HYPHEN_FLAG) != 0;
    uint32_t end = sourceOffsetAfter(start, countCodepoints(wordAt(logical)) - discretionaryHyphen);
    if (discretionaryHyphen) {
      lineWordStyles[i] = static_cast<EpdFontFamily::Style>(lineWordStyles[i] | TextBlock::DISCRETIONARY_HYPHEN_FLAG);
    }
    if (logical + 1 < words.size() && visibleOffsetAt(logical + 1) > start) {
      end = std::min(end, visibleOffsetAt(logical + 1));
    }
    sourceRanges.push_back({start, end});
  }

#ifdef THAI_RENDER_PROBE
  std::vector<uint32_t> probeVisibleOffsets;
  probeVisibleOffsets.reserve(lineWordCount);
  for (size_t i = 0; i < lineWordCount; ++i) {
    probeVisibleOffsets.push_back(visibleOffsetAt(lastBreakAt + (willReorder ? visualOrderScratch[i] : i)));
  }
#endif

  if (!lineHasFocusSplit) {
    // TextBlock flattens the vectors into its arena; they stay owned here and die at return.
    auto block = makeUniqueNoThrow<TextBlock>(lineWords, lineXPos, lineWordStyles, std::vector<uint8_t>{},
                                              std::vector<uint16_t>{}, blockStyle, std::move(lineRubyTexts),
                                              std::move(lineLinks), sourceRanges, paragraphStartWord, lineDisplay,
                                              thaiBudgets);
    if (!block || !block->valid() || !attachWordFonts(*block)) {
      LOG_ERR("PTX", "Dropping line: TextBlock or arena allocation failed");
      // Latch through the same flag as addWord() OOM: the caller releases the
      // consumed words right after this returns, so without it the section
      // would commit with this line silently missing.
      droppedWords = true;
      return;
    }
#ifdef THAI_RENDER_PROBE
    block->setProbeVisibleOffsets(std::move(probeVisibleOffsets));
    block->setProbeThaiDistribution(std::move(probeThaiDistribution));
#endif
    processLine(std::move(block), lineVisibleOffset);
    return;
  }

  // Each word is one TextBlock entry carrying its own boundary and an offset
  // to the second visual run: the bold prefix in RTL, the regular suffix in LTR.
  std::vector<uint8_t> outBoundaries;
  std::vector<uint16_t> outSplitX;
  outBoundaries.reserve(lineWordCount);
  outSplitX.reserve(lineWordCount);
  for (size_t i = 0; i < lineWordCount; i++) {
    const uint8_t boundary = focusBoundaryAt(i);
    outBoundaries.push_back(boundary);
    const int wordFont = wordFontId(lastBreakAt + (willReorder ? visualOrderScratch[i] : i), fontId);
    const auto style = getWordStyleAt(lastBreakAt + (willReorder ? visualOrderScratch[i] : i));
    const bool rtl = BidiUtils::startsWithRtl(lineWords[i].c_str());
    outSplitX.push_back(boundary == 0 ? 0
                        : rtl         ? measureFocusRtlSplitAdvance(renderer, wordFont, lineWords[i], style, boundary,
                                                                    blockStyle.characterSpacing, thaiJustificationMetrics)
                                      : measureFocusPrefixAdvance(renderer, wordFont, lineWords[i], style, boundary,
                                                                  blockStyle.characterSpacing, thaiJustificationMetrics));
  }

  auto block = makeUniqueNoThrow<TextBlock>(lineWords, lineXPos, lineWordStyles, outBoundaries, outSplitX, blockStyle,
                                            std::move(lineRubyTexts), std::move(lineLinks), sourceRanges,
                                            paragraphStartWord, lineDisplay, thaiBudgets);
  if (!block || !block->valid() || !attachWordFonts(*block)) {
    LOG_ERR("PTX", "Dropping line: TextBlock or arena allocation failed");
    droppedWords = true;  // see the non-focus branch above
    return;
  }
#ifdef THAI_RENDER_PROBE
  block->setProbeVisibleOffsets(std::move(probeVisibleOffsets));
  block->setProbeThaiDistribution(std::move(probeThaiDistribution));
#endif
  processLine(std::move(block), lineVisibleOffset);
}
