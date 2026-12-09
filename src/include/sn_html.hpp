#pragma once
// Pure: ServiceNow HTML fields (knowledge articles, descriptions) as plain text. No DuckDB headers.
#include <cstddef>
#include <string>

namespace duckdb {
namespace servicenow {

//! The text a reader sees: tags dropped, block elements as line breaks, list items as "- ", table cells separated by a
//! tab, entities decoded (named ones of HTML 4 that matter, and numeric), whitespace collapsed outside <pre>.
//! Never shown: <script>, <style>, <head>, <template>, comments, and elements hidden with the hidden attribute or by their
//! own style (display:none, visibility:hidden, font-size:0, opacity:0; entities, comments and escapes in the style undone).
//! Hiding fails closed: an end tag that would end a hidden element from outside, or with elements in it still open, is
//! ignored. Not detected: hiding by a style sheet class, colour or position. The result is untrusted text.
//! Nesting deeper than 256 is flattened; the output stops at max_output bytes, at a character boundary.
//! Never fetches anything, never expands entities recursively.
std::string HtmlToText(const std::string &html, size_t max_output = 16 * 1024 * 1024);

} // namespace servicenow
} // namespace duckdb
