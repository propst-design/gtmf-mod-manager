#include "ini_config.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <utility>

namespace gtmf::ini {

namespace {

std::string to_lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string trim_ascii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool starts_with(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool is_numeric_value(const std::string& v) {
    if (v.empty()) return false;
    size_t i = 0;
    if (v[i] == '-') {
        ++i;
        if (i >= v.size()) return false;
    }
    int dots = 0;
    int digits = 0;
    for (; i < v.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(v[i]);
        if (std::isdigit(c)) {
            ++digits;
        } else if (v[i] == '.') {
            ++dots;
            if (dots > 1) return false;
        } else {
            return false;
        }
    }
    return digits > 0;
}

std::string infer_control_type(
    const std::string& key,
    const std::string& value,
    const std::string& comment
) {
    if (value == "0" || value == "1") {
        std::string kl = to_lower_ascii(key);
        std::string cl = to_lower_ascii(comment);
        bool comment_bool = cl.find("1 =") != std::string::npos ||
                            cl.find("0 =") != std::string::npos ||
                            cl.find("1=") != std::string::npos ||
                            cl.find("0=") != std::string::npos;
        bool key_bool = kl == "enabled" ||
                        ends_with(kl, "_enabled") ||
                        ends_with(kl, "_on_start") ||
                        starts_with(kl, "show_") ||
                        starts_with(kl, "allow_") ||
                        kl == "night_glow" ||
                        kl == "smooth_units" ||
                        kl == "toolbar_collapsed" ||
                        kl == "strict_on_start";
        if (comment_bool || key_bool) {
            return "bool";
        }
    }
    if (is_numeric_value(value)) {
        return "number";
    }
    return "text";
}

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size()) {
        size_t pos = text.find('\n', start);
        if (pos == std::string::npos) {
            if (start < text.size()) lines.push_back(text.substr(start));
            break;
        }
        std::string line = text.substr(start, pos - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        start = pos + 1;
        if (start == text.size()) break;
    }
    return lines;
}

size_t find_inline_comment(const std::string& rhs) {
    for (size_t i = 0; i < rhs.size(); ++i) {
        if ((rhs[i] == ';' || rhs[i] == '#') && i > 0 && (rhs[i - 1] == ' ' || rhs[i - 1] == '\t')) {
            return i;
        }
    }
    return std::string::npos;
}

} // namespace

IniDocument parse_ini(const std::string& content) {
    IniDocument doc;
    std::string body = content;
    if (body.size() >= 3 &&
        static_cast<unsigned char>(body[0]) == 0xEF &&
        static_cast<unsigned char>(body[1]) == 0xBB &&
        static_cast<unsigned char>(body[2]) == 0xBF) {
        body.erase(0, 3);
    }

    auto ensure_section = [&](const std::string& sec_name) -> IniSection& {
        std::string low = to_lower_ascii(sec_name);
        for (auto& s : doc.sections) {
            if (to_lower_ascii(s.name) == low) return s;
        }
        doc.sections.push_back(IniSection{sec_name, {}});
        return doc.sections.back();
    };

    std::string current_section;
    std::string pending_comment;

    for (const auto& raw_line : split_lines(body)) {
        std::string t = trim_ascii(raw_line);
        if (t.empty()) {
            pending_comment.clear();
            continue;
        }
        if (t[0] == ';' || t[0] == '#') {
            std::string c = t.substr(1);
            size_t i = 0;
            while (i < c.size() && (c[i] == ';' || c[i] == '#' || c[i] == ' ' || c[i] == '\t')) ++i;
            c = trim_ascii(c.substr(i));
            if (!c.empty()) {
                if (!pending_comment.empty()) pending_comment += " ";
                pending_comment += c;
            }
            continue;
        }
        if (t.front() == '[' && t.back() == ']' && t.size() >= 2) {
            current_section = trim_ascii(t.substr(1, t.size() - 2));
            pending_comment.clear();
            ensure_section(current_section);
            continue;
        }
        size_t eq = t.find('=');
        if (eq == std::string::npos) {
            pending_comment.clear();
            continue;
        }

        std::string key = trim_ascii(t.substr(0, eq));
        if (key.empty()) {
            pending_comment.clear();
            continue;
        }
        std::string rhs = t.substr(eq + 1);
        size_t inline_pos = find_inline_comment(rhs);
        std::string val = trim_ascii(inline_pos == std::string::npos ? rhs : rhs.substr(0, inline_pos));
        if (inline_pos != std::string::npos && pending_comment.empty()) {
            pending_comment = trim_ascii(rhs.substr(inline_pos + 1));
        }

        IniField field;
        field.section = current_section;
        field.key = std::move(key);
        field.value = std::move(val);
        field.comment = std::move(pending_comment);
        field.control_type = infer_control_type(field.key, field.value, field.comment);
        pending_comment.clear();

        ensure_section(current_section).fields.push_back(std::move(field));
    }

    return doc;
}

std::string update_ini_content(
    const std::string& original,
    const std::vector<IniUpdate>& updates
) {
    if (updates.empty()) return original;

    bool has_bom = original.size() >= 3 &&
                   static_cast<unsigned char>(original[0]) == 0xEF &&
                   static_cast<unsigned char>(original[1]) == 0xBB &&
                   static_cast<unsigned char>(original[2]) == 0xBF;
    std::string body = has_bom ? original.substr(3) : original;
    const std::string eol = (body.find("\r\n") != std::string::npos) ? "\r\n" : "\n";
    bool ended_with_newline = !body.empty() && body.back() == '\n';

    struct PendingVal {
        std::string section;
        std::string key;
        std::string value;
        bool applied = false;
    };
    std::vector<PendingVal> items;
    items.reserve(updates.size());
    std::map<std::pair<std::string, std::string>, size_t> lookup;
    for (const auto& u : updates) {
        std::pair<std::string, std::string> k{to_lower_ascii(u.section), to_lower_ascii(u.key)};
        auto it = lookup.find(k);
        if (it != lookup.end()) {
            items[it->second].value = u.value;
        } else {
            lookup.emplace(k, items.size());
            items.push_back({u.section, u.key, u.value, false});
        }
    }

    std::vector<std::string> lines = split_lines(body);
    std::string current_section;
    // Track last non-empty line index inside each section so missing keys insert cleanly
    std::map<std::string, size_t> section_last_line;

    for (size_t idx = 0; idx < lines.size(); ++idx) {
        std::string& line = lines[idx];
        std::string t = trim_ascii(line);
        if (t.empty() || t[0] == ';' || t[0] == '#') continue;

        if (t.front() == '[' && t.back() == ']' && t.size() >= 2) {
            current_section = trim_ascii(t.substr(1, t.size() - 2));
            section_last_line[to_lower_ascii(current_section)] = idx;
            continue;
        }

        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;

        std::string raw_key = trim_ascii(line.substr(0, eq));
        if (raw_key.empty()) continue;

        std::string sec_low = to_lower_ascii(current_section);
        section_last_line[sec_low] = idx;

        auto it = lookup.find({sec_low, to_lower_ascii(raw_key)});
        if (it != lookup.end()) {
            PendingVal& pv = items[it->second];
            pv.applied = true;

            std::string rhs = line.substr(eq + 1);
            size_t ws_after_eq = 0;
            while (ws_after_eq < rhs.size() && (rhs[ws_after_eq] == ' ' || rhs[ws_after_eq] == '\t')) {
                ++ws_after_eq;
            }
            std::string eq_space = rhs.substr(0, ws_after_eq);
            size_t inline_pos = find_inline_comment(rhs);
            std::string trailing;
            if (inline_pos != std::string::npos) {
                size_t ws_before_comment = inline_pos;
                while (ws_before_comment > ws_after_eq &&
                       (rhs[ws_before_comment - 1] == ' ' || rhs[ws_before_comment - 1] == '\t')) {
                    --ws_before_comment;
                }
                trailing = rhs.substr(ws_before_comment);
            }
            line = line.substr(0, eq + 1) + eq_space + pv.value + trailing;
        }
    }

    // Insert any unapplied updates into their matching sections or append at EOF
    std::vector<std::pair<size_t, std::string>> insertions;
    std::vector<PendingVal> new_sections;
    for (const auto& pv : items) {
        if (pv.applied) continue;
        std::string sec_low = to_lower_ascii(pv.section);
        auto it = section_last_line.find(sec_low);
        if (it != section_last_line.end()) {
            insertions.push_back({it->second, pv.key + "=" + pv.value});
        } else {
            new_sections.push_back(pv);
        }
    }

    std::stable_sort(insertions.begin(), insertions.end(), [](const auto& a, const auto& b) {
        return a.first > b.first;
    });
    for (const auto& ins : insertions) {
        lines.insert(lines.begin() + static_cast<ptrdiff_t>(ins.first + 1), ins.second);
    }

    if (!new_sections.empty()) {
        std::map<std::string, std::vector<std::string>> grouped;
        std::vector<std::string> order;
        for (const auto& pv : new_sections) {
            std::string sl = to_lower_ascii(pv.section);
            if (!grouped.count(sl)) order.push_back(pv.section);
            grouped[sl].push_back(pv.key + "=" + pv.value);
        }
        for (const auto& sec : order) {
            if (!lines.empty() && !trim_ascii(lines.back()).empty()) {
                lines.push_back("");
            }
            if (!sec.empty()) lines.push_back("[" + sec + "]");
            for (const auto& kv : grouped[to_lower_ascii(sec)]) {
                lines.push_back(kv);
            }
        }
    }

    std::string out;
    if (has_bom) out = "\xEF\xBB\xBF";
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) out += eol;
        out += lines[i];
    }
    if (ended_with_newline && !lines.empty()) {
        out += eol;
    }
    return out;
}

} // namespace gtmf::ini
