#include "sn_html.hpp"

#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace duckdb {
namespace servicenow {

namespace {

constexpr size_t kMaxDepth = 256;

std::string Lower(std::string s) {
	for (auto &c : s) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return s;
}

//! The position of `needle` (lower case) in `hay` from `from`, ignoring case; npos if absent.
size_t FindLower(const std::string &hay, const std::string &needle, size_t from) {
	for (size_t i = from; i + needle.size() <= hay.size(); i++) {
		size_t k = 0;
		while (k < needle.size() && std::tolower(static_cast<unsigned char>(hay[i + k])) == needle[k]) {
			k++;
		}
		if (k == needle.size()) {
			return i;
		}
	}
	return std::string::npos;
}

bool IsSpace(char c) {
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

bool OneOf(const std::string &name, std::initializer_list<const char *> names) {
	for (auto n : names) {
		if (name == n) {
			return true;
		}
	}
	return false;
}

//! Elements whose content is never text for a reader.
bool IsRawSkipped(const std::string &name) {
	return OneOf(name, {"script", "style", "head", "template", "noscript", "iframe", "object", "svg", "math", "title"});
}

bool IsVoid(const std::string &name) {
	return OneOf(name, {"br", "hr", "img", "input", "meta", "link", "area", "base", "col", "embed", "source", "track", "wbr"});
}

//! Elements whose end tag may be left out: an end tag of an element around them closes them.
bool EndsImplicitly(const std::string &name) {
	return OneOf(name, {"p", "li", "dt", "dd", "option", "optgroup", "tr", "td", "th", "thead", "tbody", "tfoot", "colgroup",
	                    "caption", "rb", "rt", "rp"});
}

bool IsBlock(const std::string &name) {
	return OneOf(name, {"p",       "div",     "br",       "li",     "tr",    "h1",     "h2",     "h3",  "h4",
	                    "h5",      "h6",      "ul",       "ol",     "table", "thead",  "tbody",  "pre", "blockquote",
	                    "hr",      "section", "article",  "header", "footer", "nav",   "aside",  "dl",  "dt",
	                    "dd",      "figure",  "figcaption", "form", "fieldset", "address", "main", "caption", "details",
	                    "summary"});
}

void AppendUtf8(std::string &out, uint32_t cp) {
	if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
		cp = 0xFFFD;
	}
	if (cp < 0x80) {
		out += static_cast<char>(cp);
	} else if (cp < 0x800) {
		out += static_cast<char>(0xC0 | (cp >> 6));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	} else if (cp < 0x10000) {
		out += static_cast<char>(0xE0 | (cp >> 12));
		out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	} else {
		out += static_cast<char>(0xF0 | (cp >> 18));
		out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
		out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	}
}

struct Entity {
	const char *name;
	uint32_t cp;
};

const Entity kEntities[] = {
    {"amp", '&'},       {"lt", '<'},        {"gt", '>'},        {"quot", '"'},      {"apos", '\''},     {"nbsp", 0xA0},
    {"copy", 0xA9},     {"reg", 0xAE},      {"trade", 0x2122},  {"euro", 0x20AC},   {"pound", 0xA3},    {"yen", 0xA5},
    {"cent", 0xA2},     {"sect", 0xA7},     {"deg", 0xB0},      {"plusmn", 0xB1},   {"times", 0xD7},    {"divide", 0xF7},
    {"middot", 0xB7},   {"bull", 0x2022},   {"hellip", 0x2026}, {"ndash", 0x2013},  {"mdash", 0x2014},  {"lsquo", 0x2018},
    {"rsquo", 0x2019},  {"ldquo", 0x201C},  {"rdquo", 0x201D},  {"laquo", 0xAB},    {"raquo", 0xBB},    {"rarr", 0x2192},
    {"larr", 0x2190},   {"auml", 0xE4},     {"ouml", 0xF6},     {"uuml", 0xFC},     {"Auml", 0xC4},     {"Ouml", 0xD6},
    {"Uuml", 0xDC},     {"szlig", 0xDF},    {"eacute", 0xE9},   {"egrave", 0xE8},   {"ecirc", 0xEA},    {"aacute", 0xE1},
    {"agrave", 0xE0},   {"acirc", 0xE2},    {"iacute", 0xED},   {"oacute", 0xF3},   {"uacute", 0xFA},   {"ccedil", 0xE7},
    {"ntilde", 0xF1},   {"Eacute", 0xC9},   {"aring", 0xE5},    {"oslash", 0xF8},   {"aelig", 0xE6},    {"iexcl", 0xA1},
    {"iquest", 0xBF},   {"shy", 0xAD},      {"zwnj", 0x200C},   {"zwj", 0x200D},    {"ensp", 0x2002},   {"emsp", 0x2003},
    {"thinsp", 0x2009},
};

//! Decodes the entity at text[i] ('&') into out; returns the characters consumed, 0 if it is not an entity.
size_t DecodeEntity(const std::string &text, size_t i, std::string &out) {
	// an entity is short: look for its ';' only nearby, so that a run of '&' stays linear
	size_t semi = std::string::npos;
	for (size_t k = i + 1; k < text.size() && k <= i + 13; k++) {
		if (text[k] == ';') {
			semi = k;
			break;
		}
	}
	if (semi == std::string::npos || semi == i + 1) {
		return 0;
	}
	auto body = text.substr(i + 1, semi - i - 1);
	if (body[0] == '#') {
		uint64_t cp = 0;
		bool hex = body.size() > 1 && (body[1] == 'x' || body[1] == 'X');
		size_t start = hex ? 2 : 1;
		if (start >= body.size()) {
			return 0;
		}
		for (size_t k = start; k < body.size(); k++) {
			char c = body[k];
			int d = std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
			        : hex && std::isxdigit(static_cast<unsigned char>(c))
			            ? std::tolower(static_cast<unsigned char>(c)) - 'a' + 10
			            : -1;
			if (d < 0) {
				return 0;
			}
			cp = cp * (hex ? 16 : 10) + static_cast<uint64_t>(d);
			if (cp > 0x10FFFF) {
				cp = 0x110000; // keep it bounded: invalid
			}
		}
		AppendUtf8(out, static_cast<uint32_t>(cp));
		return semi - i + 1;
	}
	for (auto &e : kEntities) {
		if (body == e.name) {
			AppendUtf8(out, e.cp);
			return semi - i + 1;
		}
	}
	return 0;
}

//! The value of attribute `name` in the tag text (between the name and '>'), lower-cased; "" if absent. `present` says
//! whether it was there at all (for boolean attributes).
std::string Attribute(const std::string &tag, const std::string &name, bool &present) {
	present = false;
	size_t i = 0;
	while (i < tag.size()) {
		while (i < tag.size() && (IsSpace(tag[i]) || tag[i] == '/')) {
			i++;
		}
		size_t start = i;
		while (i < tag.size() && !IsSpace(tag[i]) && tag[i] != '=' && tag[i] != '/') {
			i++;
		}
		auto attr = Lower(tag.substr(start, i - start));
		while (i < tag.size() && IsSpace(tag[i])) {
			i++;
		}
		std::string value;
		if (i < tag.size() && tag[i] == '=') {
			i++;
			while (i < tag.size() && IsSpace(tag[i])) {
				i++;
			}
			if (i < tag.size() && (tag[i] == '"' || tag[i] == '\'')) {
				char q = tag[i++];
				auto end = tag.find(q, i);
				if (end == std::string::npos) {
					end = tag.size();
				}
				value = tag.substr(i, end - i);
				i = end + 1;
			} else {
				size_t vs = i;
				while (i < tag.size() && !IsSpace(tag[i])) {
					i++;
				}
				value = tag.substr(vs, i - vs);
			}
		}
		if (attr == name) {
			present = true;
			return Lower(value);
		}
		if (attr.empty() && i == start) {
			i++;
		}
	}
	return std::string();
}

bool IsHidden(const std::string &attributes) {
	bool present;
	Attribute(attributes, "hidden", present);
	if (present) {
		return true;
	}
	auto raw = Attribute(attributes, "style", present);
	std::string style;
	for (size_t k = 0; k < raw.size();) { // entities in the attribute value, as a browser decodes them
		if (raw[k] == '&') {
			if (auto n = DecodeEntity(raw, k, style)) {
				k += n;
				continue;
			}
		}
		style += raw[k++];
	}
	std::string compact; // without CSS comments, escapes and spaces
	for (size_t k = 0; k < style.size(); k++) {
		if (style.compare(k, 2, "/*") == 0) {
			auto end = style.find("*/", k + 2);
			if (end == std::string::npos) {
				break;
			}
			k = end + 1;
			continue;
		}
		if (!IsSpace(style[k]) && style[k] != '\\') {
			compact += static_cast<char>(std::tolower(static_cast<unsigned char>(style[k])));
		}
	}
	compact = ";" + compact + ";";
	for (auto hiding : {";display:none", ";visibility:hidden", ";font-size:0;", ";font-size:0px", ";font-size:0pt", ";font-size:0em",
	                    ";opacity:0;", ";opacity:0.0;", ";opacity:0%"}) {
		if (compact.find(hiding) != std::string::npos) {
			return true;
		}
	}
	return false;
}

class Writer {
public:
	explicit Writer(size_t max_p) : max(max_p) {
	}
	void Text(const std::string &s, bool pre) {
		for (auto c : s) {
			if (!pre && IsSpace(c)) {
				space = true;
				continue;
			}
			if (pre && c == '\n') {
				Raw('\n', true);
				space = false;
				continue;
			}
			Flush();
			Raw(c, pre);
		}
	}
	void Break() {
		if (!out.empty() && out.back() != '\n') {
			newline = true;
		}
		space = false;
	}
	void Cell() {
		if (!out.empty() && out.back() != '\n' && !newline) {
			tab = true;
		}
		space = false;
	}
	void Bullet() {
		Break();
		bullet = true;
	}
	bool Full() const {
		return full;
	}
	std::string Result() {
		while (!out.empty() && (out.back() == '\n' || out.back() == ' ' || out.back() == '\t')) {
			out.pop_back();
		}
		return out;
	}

private:
	void Flush() {
		if (newline) {
			Raw('\n');
			newline = false;
			tab = false;
			space = false;
		}
		if (bullet) {
			Raw('-');
			Raw(' ');
			bullet = false;
			space = false;
		}
		if (tab) {
			Raw('\t');
			tab = false;
			space = false;
		}
		if (space) {
			if (!out.empty() && out.back() != '\n' && out.back() != '\t') {
				Raw(' ');
			}
			space = false;
		}
	}
	void Raw(char c, bool keep = false) {
		if (full) {
			return;
		}
		if (out.size() >= max) {
			full = true;
			// do not end inside a UTF-8 character: drop the last one only if it is incomplete
			size_t lead = out.size();
			while (lead > 0 && out.size() - lead < 4 && (static_cast<unsigned char>(out[lead - 1]) & 0xC0) == 0x80) {
				lead--;
			}
			if (lead > 0) {
				auto b = static_cast<unsigned char>(out[lead - 1]);
				size_t need = b < 0x80 ? 1 : b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
				if (out.size() - (lead - 1) < need) {
					out.resize(lead - 1);
				}
			}
			return;
		}
		if (out.empty() && !keep && (c == '\n' || c == ' ')) {
			return;
		}
		out += c;
	}
	std::string out;
	size_t max;
	bool space = false, newline = false, tab = false, bullet = false, full = false;
};

} // namespace

//! The end of the raw element `name` that starts at `from` (just after its start tag): the position after its end tag, or the
//! end of the input. The end tag must be the name followed by whitespace, '/' or '>'; elements that can nest in themselves
//! (template, svg, math, ...) are counted. Script, style and title hold text, never elements.
size_t SkipRaw(const std::string &html, const std::string &name, size_t from) {
	const bool nests = !OneOf(name, {"script", "style", "title"});
	auto boundary = [&](size_t at) {
		return at >= html.size() || IsSpace(html[at]) || html[at] == '/' || html[at] == '>';
	};
	size_t depth = 1;
	for (size_t i = from; i < html.size(); i++) {
		if (html[i] != '<') {
			continue;
		}
		bool closing = i + 1 < html.size() && html[i + 1] == '/';
		size_t at = i + (closing ? 2 : 1);
		if (at + name.size() > html.size() || FindLower(html.substr(at, name.size()), name, 0) != 0 ||
		    !boundary(at + name.size())) {
			continue;
		}
		if (!closing) {
			if (nests) {
				depth++;
			}
			continue;
		}
		if (--depth == 0) {
			auto gt = html.find('>', at);
			return gt == std::string::npos ? html.size() : gt + 1;
		}
	}
	return html.size();
}

std::string HtmlToText(const std::string &html, size_t max_output) {
	Writer w(max_output);
	std::vector<std::string> open; // open elements, at most kMaxDepth
	size_t untracked = 0;          // elements opened beyond kMaxDepth and not closed yet
	size_t hidden_depth = 0;       // > 0: inside a hidden element, which is open[hidden_depth - 1]
	bool hide_rest = false;        // a hidden element beyond the depth limit: nothing after it is shown
	size_t pre_depth = 0;          // > 0: inside <pre>
	size_t i = 0;
	std::string text;
	auto hidden = [&]() {
		return hide_rest || hidden_depth > 0;
	};
	auto flush_text = [&]() {
		if (!text.empty()) {
			if (!hidden()) {
				std::string decoded;
				for (size_t k = 0; k < text.size();) {
					if (text[k] == '&') {
						if (auto n = DecodeEntity(text, k, decoded)) {
							k += n;
							continue;
						}
					}
					decoded += text[k++];
				}
				w.Text(decoded, pre_depth > 0);
			}
			text.clear();
		}
	};
	while (i < html.size() && !w.Full()) {
		char c = html[i];
		if (c != '<') {
			text += c;
			i++;
			continue;
		}
		// a comment, doctype or processing instruction
		if (html.compare(i, 4, "<!--") == 0) {
			flush_text();
			auto end = html.find("-->", i + 4);
			i = end == std::string::npos ? html.size() : end + 3;
			continue;
		}
		bool closing = i + 1 < html.size() && html[i + 1] == '/';
		if (i + 1 < html.size() && (html[i + 1] == '!' || html[i + 1] == '?' ||
		                            (closing && (i + 2 >= html.size() || !std::isalpha(static_cast<unsigned char>(html[i + 2])))))) {
			// also '</' without a name: a bogus comment up to the next '>'
			flush_text();
			auto end = html.find('>', i);
			i = end == std::string::npos ? html.size() : end + 1;
			continue;
		}
		size_t name_start = i + (closing ? 2 : 1);
		if (name_start >= html.size() || !std::isalpha(static_cast<unsigned char>(html[name_start]))) {
			text += c; // a lone '<' is text
			i++;
			continue;
		}
		size_t k = name_start;
		while (k < html.size() && (std::isalnum(static_cast<unsigned char>(html[k])) || html[k] == '-' || html[k] == ':')) {
			k++;
		}
		auto name = Lower(html.substr(name_start, k - name_start));
		// the end of the tag, with quoted attribute values
		size_t end = k;
		char quote = 0;
		while (end < html.size()) {
			char ch = html[end];
			if (quote) {
				if (ch == quote) {
					quote = 0;
				}
			} else if (ch == '"' || ch == '\'') {
				quote = ch;
			} else if (ch == '>') {
				break;
			}
			end++;
		}
		auto attributes = html.substr(k, (end < html.size() ? end : html.size()) - k);
		i = end < html.size() ? end + 1 : html.size();
		flush_text();
		if (closing) {
			if (IsVoid(name)) {
				continue;
			}
			if (untracked > 0) {
				untracked--; // closes one of the elements beyond the depth limit
				continue;
			}
			for (size_t d = open.size(); d > 0; d--) {
				if (open[d - 1] != name) {
					continue;
				}
				bool children_open = false; // elements in it still open that only their own end tag closes
				for (size_t p = d; p < open.size(); p++) {
					children_open = children_open || !EndsImplicitly(open[p]);
				}
				if (hidden_depth > 0 && (d < hidden_depth || (d == hidden_depth && children_open))) {
					// it would end the hidden element from outside, or with elements in it still open: ignored, the text
					// stays hidden (a browser may show some of it; this fails closed)
					break;
				}
				for (size_t p = open.size(); p >= d; p--) {
					if (open[p - 1] == "pre" && pre_depth) {
						pre_depth--;
					}
					if (hidden_depth == p) {
						hidden_depth = 0;
					}
				}
				open.resize(d - 1);
				break;
			}
			if (!hidden() && IsBlock(name)) {
				w.Break();
			}
			continue;
		}
		if (IsRawSkipped(name)) {
			i = SkipRaw(html, name, i);
			continue;
		}
		if (!hidden()) {
			if (name == "li") {
				w.Bullet();
			} else if (name == "td" || name == "th") {
				w.Cell();
			} else if (IsBlock(name)) {
				w.Break();
			}
		}
		if (IsVoid(name)) {
			continue; // '/>' closes only void elements, as in HTML
		}
		const bool hides = IsHidden(attributes);
		if (open.size() >= kMaxDepth) {
			untracked++;
			if (hides) {
				hide_rest = true; // its end cannot be tracked: hide the rest
			}
			continue;
		}
		open.push_back(name);
		if (!hidden_depth && hides) {
			hidden_depth = open.size();
		}
		if (name == "pre") {
			pre_depth++;
		}
	}
	flush_text();
	return w.Result();
}

} // namespace servicenow
} // namespace duckdb
