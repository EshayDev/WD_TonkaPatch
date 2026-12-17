#pragma once
#include "registry/parsers.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <mini/ini.h>

namespace packs {
    struct Pack {
        std::string id, title, description, before, after, provider, options, asis;
        bool enabled = true;
    };
    inline std::string lower(std::string s) {
        for (char &c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        return s;
    }
    inline std::string trim(std::string s) {
        const auto first = s.find_first_not_of(" \r\n\t");
        return first == s.npos ? "" : s.substr(first, s.find_last_not_of(" \r\n\t") - first + 1);
    }
    inline std::string pretty(std::string id) {
        bool capital = true;
        for (char &c : id) {
            if (c == '_') c = ' ';
            if (capital && c >= 'a' && c <= 'z') c -= 'a' - 'A';
            capital = c == ' ';
        }
        return id;
    }

    // A loose pack can carry pack.ini. Paired archives use <stem>.pack.ini.
    // Identity comes from the filename, never from arbitrary manifest text.
    inline std::filesystem::path manifest(const std::filesystem::path &root, const std::string &id) {
        const auto base = root / std::filesystem::path(std::u8string(id.begin(),id.end()));
        return std::filesystem::is_directory(base) ? base / "pack.ini"
            : std::filesystem::path(base).concat(".pack.ini");
    }
    inline Pack describe(const std::filesystem::path &root, const std::string &id) {
        Pack result{id, pretty(id), {}, {}, {}, {}, {}, {}};
        const auto meta = manifest(root,id);
        mINI::INIStructure ini;
        if (std::filesystem::is_regular_file(meta) && mINI::INIFile(meta.string()).read(ini)) {
            const auto pack = ini.get("Pack");
            const auto name = trim(pack.get("Name"));
            if (!name.empty() && name.find_first_of("[]\r\n") == name.npos) result.title = name;
            result.provider = trim(pack.get("Provider"));
            result.asis = trim(pack.get("ASIs"));
            if (pack.has("Enabled")) result.enabled = hooks::default_parser<bool>{}(pack.get("Enabled"));
            std::ifstream options(meta);
            bool settings = false;
            std::string pending;
            for (std::string line; std::getline(options,line);) {
                const auto s = trim(line);
                if (s.starts_with('[')) settings = lower(s) == "[settings]";
                if (settings && s.starts_with(';')) {
                    pending += s + "\n";
                    continue;
                }
                if (settings && s.contains('=') && lower(trim(s.substr(0,s.find('=')))) != "enabled")
                    result.options += pending + s + "\n";
                pending.clear();
            }
            auto desc = trim(pack.get("Description"));
            if (!desc.empty() && desc.size() <= 160 && desc.find_first_of("\r\n") == desc.npos)
                result.description = desc;
            if (pack.has("Before")) result.before = pack.get("Before");
            if (pack.has("After")) result.after = pack.get("After");
        }
        return result;
    }
    struct Section {
        std::string title, text, id;
    };
    inline std::vector<Section> split(const std::string &raw) {
        std::vector<Section> result(1);
        for (std::size_t at=0; at<raw.size();) {
            const auto end = raw.find('\n',at);
            const auto line = raw.substr(at,end == raw.npos ? raw.npos : end+1-at);
            auto s = trim(line);
            if (!at && s.starts_with("\xef\xbb\xbf")) s = trim(s.substr(3));
            const auto close = s.find(']');
            if (s.starts_with('[') && close != s.npos)
                result.push_back({lower(trim(s.substr(1,close-1))), {}, {}});
            result.back().text += line;
            at += line.size();
        }
        return result;
    }

    // Only the immediately preceding comment belongs to a key. Leave earlier notes intact.
    inline void refresh_comments(std::string &text, const Pack &p, const std::string &nl) {
        std::map<std::string, std::string> descriptions;
        if (!p.description.empty()) descriptions["enabled"] = p.description;
        std::istringstream options(p.options);
        std::string comment;
        for (std::string line; std::getline(options,line);) {
            if (line.starts_with(';')) {
                comment = trim(line.substr(1));
                continue;
            }
            const auto key = lower(trim(line.substr(0,line.find('='))));
            if (!key.empty() && !comment.empty()) descriptions.emplace(key,comment);
            comment.clear();
        }
        if (descriptions.empty()) return;

        std::string result;
        std::size_t previous = std::string::npos;
        std::istringstream input(text);
        for (std::string line; std::getline(input,line);) {
            const auto s = trim(line);
            const auto equal = s.find('=');
            if (!s.starts_with(';') && !s.starts_with('[') && equal != s.npos) {
                const auto it = descriptions.find(lower(trim(s.substr(0,equal))));
                if (it != descriptions.end()) {
                    if (previous != result.npos) {
                        const auto marker = result.find(';',previous);
                        const auto start = result.find_first_not_of(" \t",marker+1);
                        const auto end = result.find_last_not_of(" \t\r\n")+1;
                        if (end <= marker+1) result.insert(marker+1," " + it->second);
                        else result.replace(start,end-start,it->second);
                    } else {
                        const auto ending = result.ends_with("\r\n") ? "\r\n" : result.ends_with('\n') ? "\n" : nl.c_str();
                        result += line.substr(0,line.find_first_not_of(" \t")) + "; " + it->second;
                        result += ending;
                    }
                }
            }
            previous = s.starts_with(';') ? result.size() : result.npos;
            result += line;
            if (!input.eof()) result += '\n';
        }
        text.swap(result);
    }

    // Keep comments with their default, but never replace even an empty user value.
    inline std::string missing_options(const Pack &p, const mINI::INIStructure &ini,
                                       const std::string &nl) {
        const auto section = ini.get(p.title);
        std::set<std::string> added;
        std::istringstream input(p.options);
        std::string result, comments;
        for (std::string line; std::getline(input,line);) {
            if (line.starts_with(';')) {
                comments += line + nl;
                continue;
            }
            const auto key = lower(trim(line.substr(0,line.find('='))));
            if (!key.empty() && !section.has(key) && added.insert(key).second)
                result += comments + line + nl;
            comments.clear();
        }
        return result;
    }

    inline bool publish(const std::filesystem::path &path, const std::string &original, const std::string &next) {
        if (next.size() > MAXDWORD) return false;
        auto tmp = path;
        tmp += L".new." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetCurrentThreadId());
        HANDLE out = CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (out == INVALID_HANDLE_VALUE) return false;
        DWORD written = 0;
        const bool ok = WriteFile(out,next.data(),static_cast<DWORD>(next.size()),&written,nullptr)
            && written == next.size() && FlushFileBuffers(out);
        const bool closed = CloseHandle(out);
        if (ok && closed) {
            std::ifstream check(path, std::ios::binary);
            std::string current(original.size(),'\0');
            const bool unchanged = check.read(current.data(),current.size()) && current == original
                && check.peek() == std::char_traits<char>::eof() && !check.bad();
            check.close();
            if (unchanged && ReplaceFileW(path.c_str(),tmp.c_str(),nullptr,0,nullptr,nullptr)) return true;
        }
        DeleteFileW(tmp.c_str());
        return false;
    }
    inline bool mentions(std::string list, const std::string &id) {
        if (id.empty()) return false;
        for (;;) {
            const auto comma = list.find(',');
            if (lower(trim(list.substr(0,comma))) == lower(id)) return true;
            if (comma == list.npos) return false;
            list.erase(0,comma+1);
        }
    }
    inline bool precedes(const Pack &a, const Pack &b) {
        return mentions(a.before,b.id) || mentions(b.after,a.id);
    }

    template<class Log>
    std::vector<Pack> arrange(const std::filesystem::path &path, const std::filesystem::path &root,
                                     const std::vector<std::string> &files, const mINI::INIStructure &ini,
                                     bool discover, Log log) {
        std::ifstream in(path, std::ios::binary);
        const std::string raw{std::istreambuf_iterator<char>(in), {}};
        in.close();
        auto blocks = split(raw);
        const std::string nl = raw.contains("\r\n") ? "\r\n" : "\n";
        std::map<std::string, Pack> catalog;
        std::map<std::string, std::string> titles;
        std::map<std::string, unsigned> names, ids, headers;
        for (const auto &s : blocks) ++headers[s.title];
        for (const auto &id : files) {
            if (id.empty() || id.find_first_of("[]\r\n") != id.npos || trim(id) != id) {
                log("Skipped invalid pack name: " + id);
                continue;
            }
            if (catalog.contains(id)) continue;
            auto &p = catalog.emplace(id,describe(root,id)).first->second;
            ++ids[lower(id)];
            ++names[lower(trim(p.title))];
        }
        // Reserve the entire fallback namespace, including when a collision disappears.
        std::set<std::string> installed;
        for (auto &[id,p] : catalog) {
            const auto title = lower(trim(p.title));
            const auto fallback = "Pack: " + id;
            const bool explicitId = headers.contains(lower(fallback));
            const bool reserved = title.empty() || title != lower(p.title) || title.starts_with("pack: ") ||
                title == "loader" || title == "tonkatools" || title == "logging" || title == "packs";
            if (ids.at(lower(id)) > 1) {
                log("Skipped case-insensitive pack ID collision: " + id);
                continue;
            }
            if (!explicitId && !reserved && names.at(title) > 1 && headers.contains(title)) {
                log("Skipped ambiguous pack: " + id + ". Use [" + fallback + "] for a unique ID.");
                continue;
            }
            if (explicitId || reserved || names.at(title) > 1) p.title = fallback;
            titles.emplace(lower(p.title),id);
            installed.insert(id);
        }
        std::set<std::string> seen;
        for (auto &s : blocks) {
            if (!titles.contains(s.title)) continue;
            auto id = titles.at(s.title);
            if (!seen.insert(id).second) continue;
            if (headers.at(s.title) > 1) {
                log("Skipped duplicate mod section: " + s.title);
                continue;
            }
            s.id = id;
            refresh_comments(s.text,catalog.at(id),nl);
            if (!discover) continue;
            const auto extra = missing_options(catalog.at(id),ini,nl);
            if (extra.empty()) continue;
            const auto end = s.text.find('\n',s.text.find_last_not_of(" \t\r\n"));
            if (end == s.text.npos) s.text += nl + extra;
            else s.text.insert(end+1,extra);
        }
        if (discover) for (const auto &id : installed) {
            if (seen.contains(id)) continue;
            const auto &p = catalog.at(id);
            std::size_t first = 0, last = blocks.size();
            for (std::size_t i=0;i<blocks.size();++i) {
                if (blocks[i].id.empty()) continue;
                const auto &other = catalog.at(blocks[i].id);
                if (precedes(p,other)) last = std::min(last,i);
                if (precedes(other,p)) first = i+1;
            }
            if (first > last) {
                log("Conflicting priority hints for " + id + ". Keeping user order and adding last.");
                last = blocks.size();
            }
            const auto description = p.description.empty() ? "Enable " + pretty(id) + "." : p.description;
            std::string text = "[" + p.title + "]" + nl + "; " + description + nl + (p.enabled ? "Enabled=true" : "Enabled=false") + nl;
            text += missing_options(p,ini,nl);
            text += nl;
            blocks.insert(blocks.begin()+last, Section{lower(p.title),text,id});
            log("Added pack " + id + " at " + (last+1 == blocks.size() ? "lowest priority" : "priority before " + blocks[last+1].id));
        }
        if (!raw.empty()) {
            std::string next;
            for (const auto &s : blocks) {
                if (!s.id.empty() && !seen.contains(s.id) && !next.empty() && !next.ends_with(nl+nl))
                    next += next.ends_with(nl) ? nl : nl+nl;
                next += s.text;
            }
            if (next != raw && !publish(path,raw,next)) log("Could not update INI or file changed during discovery. Using in-memory order.");
        }
        std::vector<Pack> order;
        for (const auto &s : blocks) {
            if (s.id.empty()) continue;
            const auto &pack = catalog.at(s.id);
            if (seen.contains(s.id) ? hooks::default_parser<bool>{}(ini.get(s.title).get("Enabled")) : pack.enabled)
                order.push_back(pack);
        }
        for (std::size_t i=0; i<order.size(); ++i)
            for (std::size_t j=i+1; j<order.size(); ++j)
                if (precedes(order[j],order[i])) log("Manual order overrides suggestion: " + order[j].id + " before " + order[i].id);
        return order;
    }
}
