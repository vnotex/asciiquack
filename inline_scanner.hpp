/// @file inline_scanner.hpp
/// @brief Hand-written scanners for AsciiDoc inline quotes and source spans.
///
/// This file provides @c scan_inline_quotes(), the definitive implementation
/// of inline-quote substitution, replacing the former regex-based @c sub_quotes()
/// that previously existed in substitutors.hpp.
/// @c scan_inline_spans() uses the same quote boundaries on raw source, before
/// substitutions change byte offsets, and also recognizes inline macros.
///
/// == Why a hand-written scanner instead of re2c / lemon? ==
///
/// The inline-markup patterns in sub_quotes() require two features that are
/// outside the scope of pure DFA (re2c) or LALR(1) (lemon) tools:
///
///   1. **Lookahead assertions** – e.g. @c (?=[^*a-zA-Z0-9]|$) to verify
///      the character following the closing marker without consuming it.
///   2. **Context-sensitive opening boundaries** – whether a single @c *
///      starts a constrained span depends on the character immediately
///      @em before it, which must be tracked across the scan loop.
///
/// re2c generates a byte-level DFA that can express character classes and
/// fixed-length lookaheads, but it cannot backtrack or test multi-character
/// context in the way these patterns demand.  Lemon is a parser generator
/// for LALR(1) grammars and is therefore a poor match for sub-word inline
/// transformations.  Negative lookahead and back-references are equivalent
/// issues: they require either backtracking or runtime context that a
/// standard DFA cannot encode.
///
/// == What the scanner does instead ==
///
/// The scanner is a straightforward character loop:
///
///   - The "preceding character" constraint is satisfied by inspecting
///     @c out.back() (the last byte written to the output buffer).
///   - The "following character" lookahead is satisfied by checking
///     @c text[close + 1] after locating the candidate closing marker.
///   - Non-greedy matching is achieved by returning the *first* closing
///     marker position that passes all constraints.
///
/// This gives O(n) throughput per call (amortized; worst case O(n²) for
/// degenerate inputs with many unmatched markers, which do not appear in
/// practice).  Compared with the 13-regex chain in sub_quotes(), which
/// makes 13 linear passes over the string with PCRE2, the scanner makes
/// a single pass – a theoretical ~13× speedup for inline-heavy text.
///
/// == Patterns handled (identical semantics to sub_quotes()) ==
///
///   Unconstrained (double markers, no boundary restriction):
///     **text**  → <strong>text</strong>   (content recursively processed)
///     __text__  → <em>text</em>           (content recursively processed)
///     ``text``  → <code>text</code>       (content recursively processed)
///     ##text##  → <mark>text</mark>       (content recursively processed)
///     ^^text^^  → <sup>text</sup>         (content recursively processed)
///     ~~text~~  → <sub>text</sub>         (content recursively processed)
///
///   Constrained (single markers, boundary rules apply):
///     *text*    → <strong>text</strong>   (content recursively processed)
///     _text_    → <em>text</em>           (content recursively processed)
///     `text`    → <code>text</code>       (content recursively processed)
///     +text+    → <code>text</code>  (legacy monospace; verbatim)
///     #text#    → <mark>text</mark>       (content recursively processed)
///     ^text^    → <sup>text</sup>    (no whitespace in content)
///     ~text~    → <sub>text</sub>    (no whitespace in content)
///
/// Recursive processing: the content of all span types except `+plus+` is
/// recursively scanned so that nested inline markup is
/// rendered (e.g. `code _var_` renders italic inside the code span,
/// matching asciidoctor's "normal" substitution group for monospace spans).
/// Only `+plus+` (legacy monospace passthrough) is verbatim.

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace asciiquack {

enum class InlineKind { Link, Image, Xref, Attribute, Markup, Stem, Anchor };

/// Half-open UTF-8 byte ranges within one physical source line. The body is
/// the target (not the label), name, or inner markup / math expression.
struct InlineSpan {
    InlineKind kind;
    std::size_t start, end, body_start, body_end;
};

namespace inline_detail {

using sz = std::size_t;
using View = std::string_view;

constexpr bool alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

constexpr bool alnum(char c) {
    return alpha(c) || (c >= '0' && c <= '9');
}

constexpr bool whitespace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// The renderer sees the previous *output* byte, which may be the end of
// an HTML tag. The source scanner sees the preceding source byte instead.
inline std::optional<InlineSpan> quote_at(View text, sz i, char prev)
{
    const char marker = text[i];
    if (View("*_`+#^~").find(marker) == View::npos) return {};

    // Unconstrained double markers take precedence. An empty or unmatched
    // double marker can still start a constrained span.
    if (marker != '+' && i + 1 < text.size() && text[i + 1] == marker) {
        const sz close = text.find(text.substr(i, 2), i + 2);
        if (close != View::npos && close > i + 2)
            return InlineSpan{InlineKind::Markup, i, close + 2, i + 2, close};
    }

    const sz from = i + 1;
    if (from == text.size() || whitespace(text[from])) return {};
    const bool script = marker == '^' || marker == '~';
    if (!script && (prev == marker || alnum(prev))) return {};
    if (marker == '*' && (prev == '/' || prev == ':')) return {};
    if (marker == '#' && !alnum(text[from])) return {};

    for (sz k = from + 1; k < text.size(); ++k) {
        if (script && whitespace(text[k])) return {};
        if (marker == '#' && text[k] == '\n') return {};
        if (text[k] != marker) continue;
        const char after = k + 1 < text.size() ? text[k + 1] : '\0';
        const bool boundary = !alnum(after) && after != marker;
        // A single '#' may not occur inside a constrained highlight.
        if (marker == '#' && (!alnum(text[k - 1]) || !boundary)) return {};
        if (script || (boundary && !whitespace(text[k - 1])))
            return InlineSpan{InlineKind::Markup, i, k + 1, from, k};
    }
    return {};
}

inline View quote_tag(char marker)
{
    switch (marker) {
        case '*': return "strong";
        case '_': return "em";
        case '#': return "mark";
        case '^': return "sup";
        case '~': return "sub";
        default:  return "code";
    }
}

inline void append_quotes(std::string& out, View text)
{
    for (sz i = 0; i < text.size(); ) {
        const auto span = quote_at(text, i, i == 0 ? '\0' : out.back());
        if (!span) {
            out += text[i++];
            continue;
        }
        const View tag = quote_tag(text[i]);
        out += '<'; out += tag; out += '>';
        const View body = text.substr(span->body_start, span->body_end - span->body_start);
        if (text[i] == '+') out += body;
        else append_quotes(out, body);
        out += "</"; out += tag; out += '>';
        i = span->end;
    }
}

// Locate the actual end of an attribute list or a pass / math body. Escaped
// brackets stay in the source range: unescaping would invalidate offsets.
inline sz close_bracket(View line, sz open)
{
    for (sz k = open + 1; k < line.size(); ++k) {
        if (line[k] == ']') return k;
        if (line[k] == '\\' && k + 1 < line.size()) ++k;
    }
    return View::npos;
}

inline sz passthrough_end(View line, sz i)
{
    if (line[i] == '+' && line.substr(i, 2) == "++") {
        const sz width = line.substr(i, 3) == "+++" ? 3 : 2;
        const sz close = line.find(line.substr(i, width), i + width);
        if (close != View::npos) return close + width;
    } else if (line[i] == 'p' && line.substr(i, 5) == "pass:") {
        sz open = i + 5;
        while (open < line.size() && ((line[open] >= 'a' && line[open] <= 'z') ||
                                      line[open] == ',')) ++open;
        if (open < line.size() && line[open] == '[') {
            const sz close = close_bracket(line, open);
            if (close != View::npos) return close + 1;
        }
    }
    return View::npos;
}

inline bool anchor_id(View id)
{
    if (id.empty() || !(alpha(id.front()) || id.front() == '_' || id.front() == ':' ||
                        static_cast<unsigned char>(id.front()) >= 0x80)) return false;
    for (char c : id) {
        if (!alnum(c) && c != '_' && c != '-' && c != '.' && c != ':' &&
            static_cast<unsigned char>(c) < 0x80) return false;
    }
    return true;
}

// [[id,reftext]], [#id] and <<target,label>>. Section titles used as
// cross-references can contain spaces; anchor names cannot.
inline std::optional<InlineSpan> reference_at(View line, sz i)
{
    const View prefix = line.substr(i, 2);
    const bool xref = prefix == "<<";
    if (!xref && prefix != "[[" && prefix != "[#") return {};
    const View suffix = xref ? ">>" : prefix == "[[" ? "]]" : "]";
    const sz close = line.find(suffix, i + 2);
    if (close == View::npos) return {};
    const View body = line.substr(i + 2, close - i - 2);
    View name = body.substr(0, body.find(prefix == "[#" ? "." : ","));
    if (xref) {
        if (name.find_first_of("<>") != View::npos) return {};
        while (!name.empty() && whitespace(name.front())) name.remove_prefix(1);
        while (!name.empty() && whitespace(name.back())) name.remove_suffix(1);
        if (name.empty()) return {};
    } else if (!anchor_id(name)) return {};
    const sz start = static_cast<sz>(name.data() - line.data());
    return InlineSpan{xref ? InlineKind::Xref : InlineKind::Anchor,
                      i, close + suffix.size(), start, start + name.size()};
}

inline std::optional<InlineSpan> url_at(View line, sz i, sz host)
{
    sz end = host;
    int parens = 0;
    while (end < line.size()) {
        const char c = line[end];
        if (whitespace(c) || c == '<' || c == '>' || c == '[' || c == ']' || c == '"') break;
        if (c == '(') ++parens;
        if (c == ')' && --parens < 0) break;
        ++end;
    }
    if (end == host) return {};
    if (end < line.size() && line[end] == '[') {
        const sz close = close_bracket(line, end);
        if (close != View::npos) return InlineSpan{InlineKind::Link, i, close + 1, i, end};
    }
    // Sentence punctuation is not part of an unlabelled URL.
    while (end > host && View(".,;:!?").find(line[end - 1]) != View::npos) --end;
    if (end == host) return {};
    return InlineSpan{InlineKind::Link, i, end, i, end};
}

inline std::optional<InlineSpan> macro_at(View line, sz i)
{
    sz colon = i;
    while (colon < line.size() && line[colon] >= 'a' && line[colon] <= 'z') ++colon;
    if (colon == line.size() || line[colon] != ':') return {};
    const View name = line.substr(i, colon - i);
    const sz from = colon + 1;
    if (name == "mailto") return url_at(line, i, from);
    if ((name == "http" || name == "https" || name == "ftp" || name == "irc" ||
         name == "file") && line.substr(from, 2) == "//") return url_at(line, i, from + 2);

    InlineKind kind;
    if (name == "link") kind = InlineKind::Link;
    else if (name == "image") kind = InlineKind::Image;
    else if (name == "xref") kind = InlineKind::Xref;
    else if (name == "anchor") kind = InlineKind::Anchor;
    else if (name == "stem" || name == "latexmath" || name == "asciimath") kind = InlineKind::Stem;
    else return {};

    sz open = from;
    if (kind != InlineKind::Stem) {
        if (from == line.size() || line[from] == ':') return {}; // not a block macro
        while (open < line.size() && line[open] != '[' && !whitespace(line[open])) ++open;
        if (open == from) return {};
        if (kind == InlineKind::Anchor && !anchor_id(line.substr(from, open - from))) return {};
    }
    if (open == line.size() || line[open] != '[') return {};
    const sz close = close_bracket(line, open);
    if (close == View::npos) return {};
    if (kind == InlineKind::Stem) return InlineSpan{kind, i, close + 1, open + 1, close};
    return InlineSpan{kind, i, close + 1, from, open};
}

inline std::optional<InlineSpan> span_at(View line, sz i)
{
    const char c = line[i];
    const char prev = i == 0 ? '\0' : line[i - 1];
    if (c == '[' || c == '<') return reference_at(line, i);
    if (c == '{') {
        const sz from = i + 1;
        if (from == line.size() || !(alnum(line[from]) || line[from] == '_')) return {};
        sz k = from + 1;
        while (k < line.size() && (alnum(line[k]) || line[k] == '_' || line[k] == '-')) ++k;
        if (k < line.size() && line[k] == '}')
            return InlineSpan{InlineKind::Attribute, i, k + 1, from, k};
        return {};
    }
    if (c >= 'a' && c <= 'z') {
        if (alnum(prev) || prev == '_' || prev == ':') return {};
        return macro_at(line, i);
    }
    return quote_at(line, i, prev);
}

// Rendering also needs the regions that the source map deliberately skips.
// Advance over an escaped macro as a unit, including its URL and label.
struct SourceToken {
    sz end;
    std::optional<InlineSpan> span;
    bool escaped;
    bool passthrough;
};

inline SourceToken source_token(View text, sz i)
{
    const bool escaped = text[i] == '\\';
    if (escaped && ++i == text.size()) return {i, {}, true, false};
    const sz end = passthrough_end(text, i);
    if (end != View::npos) return {end, {}, escaped, true};
    const auto span = span_at(text, i);
    // A backslash only owns a recognized construct. In particular, a literal
    // backslash must not swallow the next macro's escape character.
    if (escaped && !span) return {i, {}, false, false};
    return {span ? span->end : i + 1, span, escaped, false};
}

} // namespace inline_detail

/// Apply inline quote substitutions after special-character substitution.
[[nodiscard]] inline std::string scan_inline_quotes(const std::string& text)
{
    std::string out;
    out.reserve(text.size() + text.size() / 4);
    inline_detail::append_quotes(out, text);
    return out;
}

/// Scan raw source left to right. The outermost match owns its entire range,
/// including the label, so spans are ordered and never overlap. Consume an
/// escaped macro as a unit to avoid rediscovering its target as a bare URL.
[[nodiscard]] inline std::vector<InlineSpan> scan_inline_spans(std::string_view line)
{
    std::vector<InlineSpan> spans;
    for (std::size_t i = 0; i < line.size(); ) {
        const auto token = inline_detail::source_token(line, i);
        if (token.span && !token.escaped) spans.push_back(*token.span);
        i = token.end;
    }
    return spans;
}

} // namespace asciiquack
