#include "gamedata/json.hpp"

#include <charconv>

#include "gamedata/format.hpp"

namespace gamedata::json {
    namespace {
        class Parser {
          public:
            explicit Parser(std::string_view text) : s_(text) {}

            auto document() -> Value {
                auto v = value();
                skip();
                if (i_ != s_.size()) {
                    throw Error("Trailing JSON data");
                }
                return v;
            }

          private:
            void skip() {
                while (i_ < s_.size() &&
                       (s_[i_] == ' ' || s_[i_] == '\n' || s_[i_] == '\r' || s_[i_] == '\t')) {
                    ++i_;
                }
            }
            auto peek() -> char {
                skip();
                if (i_ >= s_.size()) {
                    throw Error("Unexpected end of JSON");
                }
                return s_[i_];
            }
            void expect(char c) {
                if (peek() != c) {
                    throw Error(std::string("Expected '") + c + "' in JSON");
                }
                ++i_;
            }
            auto literal(std::string_view word) -> bool {
                if (s_.substr(i_, word.size()) == word) {
                    i_ += word.size();
                    return true;
                }
                return false;
            }

            auto value() -> Value {
                const char c = peek();
                if (c == '{') {
                    ++i_;
                    auto obj = std::make_shared<Object>();
                    if (peek() != '}') {
                        do {
                            auto key = string();
                            expect(':');
                            obj->emplace_back(std::move(key), value());
                        } while (peek() == ',' && (++i_, true));
                    }
                    expect('}');
                    return Value {obj};
                }
                if (c == '[') {
                    ++i_;
                    auto arr = std::make_shared<Array>();
                    if (peek() != ']') {
                        do {
                            arr->push_back(value());
                        } while (peek() == ',' && (++i_, true));
                    }
                    expect(']');
                    return Value {arr};
                }
                if (c == '"') {
                    return Value {string()};
                }
                if (literal("true")) {
                    return Value {true};
                }
                if (literal("false")) {
                    return Value {false};
                }
                if (literal("null")) {
                    return Value {nullptr};
                }
                const auto begin = s_.data() + i_;
                // Unsigned integers stay exact: entity IDs exceed a double's precision.
                std::uint64_t whole = 0;
                const auto [int_end, int_ec] = std::from_chars(begin, s_.data() + s_.size(), whole);
                if (int_ec == std::errc {} && int_end != begin &&
                    (int_end == s_.data() + s_.size() ||
                     (*int_end != '.' && *int_end != 'e' && *int_end != 'E'))) {
                    i_ += static_cast<std::size_t>(int_end - begin);
                    return Value {whole};
                }
                double d = 0;
                const auto [end, ec] = std::from_chars(begin, s_.data() + s_.size(), d);
                if (ec != std::errc {} || end == begin) {
                    throw Error("Invalid JSON value");
                }
                i_ += static_cast<std::size_t>(end - begin);
                return Value {d};
            }

            auto string() -> std::string {
                expect('"');
                std::string out;
                while (i_ < s_.size() && s_[i_] != '"') {
                    char c = s_[i_++];
                    if (c == '\\') {
                        if (i_ >= s_.size()) {
                            break;
                        }
                        const char e = s_[i_++];
                        switch (e) {
                            case 'n': c = '\n'; break;
                            case 't': c = '\t'; break;
                            case 'r': c = '\r'; break;
                            case 'b': c = '\b'; break;
                            case 'f': c = '\f'; break;
                            case 'u': {
                                // The specs are ASCII; \u escapes outside it are rejected.
                                unsigned code = 0;
                                const auto [p, ec2] = std::from_chars(s_.data() + i_, s_.data() + i_ + 4, code, 16);
                                if (ec2 != std::errc {} || p != s_.data() + i_ + 4 || code > 0x7F) {
                                    throw Error("Unsupported JSON escape");
                                }
                                i_ += 4;
                                c = static_cast<char>(code);
                                break;
                            }
                            default: c = e; break;
                        }
                    }
                    out.push_back(c);
                }
                if (i_ >= s_.size()) {
                    throw Error("Unterminated JSON string");
                }
                ++i_;
                return out;
            }

            std::string_view s_;
            std::size_t      i_ = 0;
        };
    } // namespace

    auto Value::object() const -> const Object & {
        if (const auto *o = std::get_if<std::shared_ptr<Object>>(&v)) {
            return **o;
        }
        throw Error("Expected a JSON object");
    }

    auto Value::array() const -> const Array & {
        if (const auto *a = std::get_if<std::shared_ptr<Array>>(&v)) {
            return **a;
        }
        throw Error("Expected a JSON array");
    }

    auto Value::str() const -> const std::string & {
        if (const auto *s = std::get_if<std::string>(&v)) {
            return *s;
        }
        throw Error("Expected a JSON string");
    }

    auto Value::number() const -> double {
        if (const auto *d = std::get_if<double>(&v)) {
            return *d;
        }
        if (const auto *n = std::get_if<std::uint64_t>(&v)) {
            return static_cast<double>(*n);
        }
        throw Error("Expected a JSON number");
    }

    auto Value::integer() const -> std::uint64_t {
        if (const auto *n = std::get_if<std::uint64_t>(&v)) {
            return *n;
        }
        throw Error("Expected a JSON integer");
    }

    auto Value::has(std::string_view key) const -> bool {
        for (const auto &[k, value] : object()) {
            if (k == key) {
                return true;
            }
        }
        return false;
    }

    auto Value::operator[](std::string_view key) const -> const Value & {
        for (const auto &[k, value] : object()) {
            if (k == key) {
                return value;
            }
        }
        throw Error("Missing JSON key " + std::string(key));
    }

    auto Value::operator[](std::size_t index) const -> const Value & {
        return array().at(index);
    }

    auto parse(std::string_view text) -> Value {
        return Parser(text).document();
    }
} // namespace gamedata::json
