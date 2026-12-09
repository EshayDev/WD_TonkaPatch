#include "gamedata/lua_bytecode.hpp"

#include <cstring>

#include <algorithm>
#include <array>

namespace gamedata::lua {
    namespace {
        constexpr std::array<std::uint8_t, 12> k_header {0x1B, 'L', 'u', 'a', 0x51, 0, 1, 4, 8, 4, 4, 0};

        // Lua 5.1 opcodes used here, and the instruction layout:
        // op 6 bits, A 8, C 9, B 9; Bx 18; sBx biased by 131071.
        enum Op : std::uint32_t {
            LOADK     = 1,
            LOADBOOL  = 2,
            GETGLOBAL = 5,
            GETTABLE  = 6,
            SETTABLE  = 9,
            JMP       = 22,
            EQ        = 23,
            LT        = 24,
            LE        = 25,
            TEST      = 26,
            TESTSET   = 27,
            CALL      = 28,
            FORLOOP   = 31,
            FORPREP   = 32,
            TFORLOOP  = 33,
            CLOSURE   = 36,
        };
        constexpr std::uint32_t k_rk = 256;

        constexpr auto op(std::uint32_t i) -> std::uint32_t {
            return i & 63;
        }
        constexpr auto arg_a(std::uint32_t i) -> std::uint32_t {
            return (i >> 6) & 255;
        }
        constexpr auto arg_b(std::uint32_t i) -> std::uint32_t {
            return (i >> 23) & 511;
        }
        constexpr auto arg_c(std::uint32_t i) -> std::uint32_t {
            return (i >> 14) & 511;
        }
        constexpr auto arg_bx(std::uint32_t i) -> std::uint32_t {
            return i >> 14;
        }
        constexpr auto make_abc(Op o, std::uint32_t a, std::uint32_t b, std::uint32_t c) -> std::uint32_t {
            return o | a << 6 | c << 14 | b << 23;
        }
        constexpr auto make_abx(Op o, std::uint32_t a, std::uint32_t bx) -> std::uint32_t {
            return o | a << 6 | bx << 14;
        }
        constexpr auto make_asbx(Op o, std::uint32_t a, std::int32_t sbx) -> std::uint32_t {
            return make_abx(o, a, static_cast<std::uint32_t>(sbx + 131071));
        }

        class Reader {
          public:
            explicit Reader(std::span<const std::uint8_t> data) : data_(data) {}

            auto take(std::size_t n) -> std::span<const std::uint8_t> {
                if (n > data_.size() - pos_) {
                    throw Error("Truncated Lua bytecode");
                }
                auto out = data_.subspan(pos_, n);
                pos_ += n;
                return out;
            }
            template <typename T> auto get() -> T {
                T value;
                std::memcpy(&value, take(sizeof(T)).data(), sizeof(T));
                return value;
            }
            auto count() -> std::size_t {
                const auto n = get<std::int32_t>();
                if (n < 0) {
                    throw Error("Invalid Lua bytecode count");
                }
                return static_cast<std::size_t>(n);
            }
            auto string() -> std::optional<std::string> {
                const auto size = get<std::uint64_t>();
                if (size == 0) {
                    return std::nullopt;
                }
                const auto bytes = take(size);
                return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size() - 1);
            }
            [[nodiscard]] auto done() const -> bool {
                return pos_ == data_.size();
            }
            void skip(std::size_t n) {
                take(n);
            }

          private:
            std::span<const std::uint8_t> data_;
            std::size_t                   pos_ = 0;
        };

        auto read_proto(Reader &r, int depth) -> Proto {
            if (depth > 200) {
                throw Error("Lua prototypes nested too deeply");
            }
            Proto f;
            f.source    = r.string();
            f.line      = r.get<std::int32_t>();
            f.last_line = r.get<std::int32_t>();
            f.upvalues  = r.get<std::uint8_t>();
            f.params    = r.get<std::uint8_t>();
            f.vararg    = r.get<std::uint8_t>();
            f.max_stack = r.get<std::uint8_t>();
            f.code.resize(r.count());
            for (auto &i : f.code) {
                i = r.get<std::uint32_t>();
            }
            const auto constants = r.count();
            f.constants.reserve(constants);
            for (std::size_t i = 0; i < constants; ++i) {
                switch (r.get<std::uint8_t>()) {
                    case 0: f.constants.emplace_back(std::monostate {}); break;
                    case 1: f.constants.emplace_back(r.get<std::uint8_t>() != 0); break;
                    case 3: f.constants.emplace_back(r.get<float>()); break;
                    case 4: {
                        auto s = r.string();
                        f.constants.emplace_back(s ? std::move(*s) : std::string());
                        break;
                    }
                    default: throw Error("Unknown Lua constant type");
                }
            }
            const auto protos = r.count();
            f.protos.reserve(protos);
            for (std::size_t i = 0; i < protos; ++i) {
                f.protos.push_back(read_proto(r, depth + 1));
            }
            f.line_info.resize(r.count());
            for (auto &line : f.line_info) {
                line = r.get<std::int32_t>();
            }
            f.locals.resize(r.count());
            for (auto &v : f.locals) {
                v.name  = r.string();
                v.start = r.get<std::int32_t>();
                v.end   = r.get<std::int32_t>();
            }
            f.upvalue_names.resize(r.count());
            for (auto &name : f.upvalue_names) {
                name = r.string();
            }
            return f;
        }

        template <typename T> void put(Bytes &out, T value) {
            const auto *p = reinterpret_cast<const std::uint8_t *>(&value);
            out.insert(out.end(), p, p + sizeof(T));
        }
        void put_count(Bytes &out, std::size_t n) {
            put(out, static_cast<std::int32_t>(n));
        }
        void put_string(Bytes &out, const std::optional<std::string> &s) {
            if (!s) {
                put(out, std::uint64_t {0});
                return;
            }
            put(out, static_cast<std::uint64_t>(s->size() + 1));
            out.insert(out.end(), s->begin(), s->end());
            out.push_back(0);
        }

        void write_proto(Bytes &out, const Proto &f) {
            put_string(out, f.source);
            put(out, f.line);
            put(out, f.last_line);
            out.insert(out.end(), {f.upvalues, f.params, f.vararg, f.max_stack});
            put_count(out, f.code.size());
            for (const auto i : f.code) {
                put(out, i);
            }
            put_count(out, f.constants.size());
            for (const auto &k : f.constants) {
                if (std::holds_alternative<std::monostate>(k)) {
                    out.push_back(0);
                } else if (const auto *b = std::get_if<bool>(&k)) {
                    out.insert(out.end(), {1, static_cast<std::uint8_t>(*b ? 1 : 0)});
                } else if (const auto *n = std::get_if<float>(&k)) {
                    out.push_back(3);
                    put(out, *n);
                } else {
                    out.push_back(4);
                    put_string(out, std::get<std::string>(k));
                }
            }
            put_count(out, f.protos.size());
            for (const auto &p : f.protos) {
                write_proto(out, p);
            }
            put_count(out, f.line_info.size());
            for (const auto line : f.line_info) {
                put(out, line);
            }
            put_count(out, f.locals.size());
            for (const auto &v : f.locals) {
                put_string(out, v.name);
                put(out, v.start);
                put(out, v.end);
            }
            put_count(out, f.upvalue_names.size());
            for (const auto &name : f.upvalue_names) {
                put_string(out, name);
            }
        }

        auto is_string(const Proto &f, std::uint32_t index, std::string_view value) -> bool {
            if (index >= f.constants.size()) {
                return false;
            }
            const auto *s = std::get_if<std::string>(&f.constants[index]);
            return s != nullptr && *s == value;
        }

        auto constant(Proto &f, Constant value) -> std::uint32_t {
            const auto it = std::find(f.constants.begin(), f.constants.end(), value);
            if (it != f.constants.end()) {
                return static_cast<std::uint32_t>(it - f.constants.begin());
            }
            f.constants.push_back(std::move(value));
            if (f.constants.size() > 256) {
                throw Error("Too many constants for an RK operand");
            }
            return static_cast<std::uint32_t>(f.constants.size() - 1);
        }
    } // namespace

    auto load(std::span<const std::uint8_t> data) -> Proto {
        if (data.size() < k_header.size() || !std::equal(k_header.begin(), k_header.end(), data.begin())) {
            throw Error("Not a Dunia Lua 5.1 chunk");
        }
        Reader r(data);
        r.skip(k_header.size());
        auto main = read_proto(r, 0);
        if (!r.done()) {
            throw Error("Trailing data after Lua chunk");
        }
        return main;
    }

    auto save(const Proto &main) -> Bytes {
        Bytes out(k_header.begin(), k_header.end());
        write_proto(out, main);
        return out;
    }

    auto export_function(Proto &main, std::string_view name) -> Proto & {
        const auto   &code  = main.code;
        Proto        *found = nullptr;
        std::size_t   hits  = 0;
        for (std::size_t pc = 0; pc + 1 < code.size(); ++pc) {
            const auto closure = code[pc];
            const auto store   = code[pc + 1];
            if (op(closure) != CLOSURE || op(store) != SETTABLE || arg_c(store) != arg_a(closure)) {
                continue;
            }
            const auto key = arg_b(store);
            bool       hit = false;
            if ((key & k_rk) != 0) {
                hit = is_string(main, key & 255, name);
            } else if (pc > 0) {
                // Past 256 constants the key is LOADKed into a register first.
                const auto load_key = code[pc - 1];
                hit = op(load_key) == LOADK && arg_a(load_key) == key && is_string(main, arg_bx(load_key), name);
            }
            if (hit && arg_bx(closure) < main.protos.size()) {
                found = &main.protos[arg_bx(closure)];
                ++hits;
            }
        }
        if (hits != 1) {
            throw Error("Cannot locate export." + std::string(name) + " uniquely");
        }
        return *found;
    }

    void add_entity_call(Proto &f, std::string_view function, std::string_view entity,
                         std::span<const float> args) {
        const auto &code = f.code;
        if (f.params != 1 || code.empty() || op(code[0]) != GETTABLE || arg_a(code[0]) != 0 ||
            arg_b(code[0]) != 0 || (arg_c(code[0]) & k_rk) == 0 || !is_string(f, arg_c(code[0]) & 255, "_graph")) {
            throw Error("Unexpected Lua handler prologue");
        }
        const bool has_jumps = std::any_of(code.begin(), code.end(), [](std::uint32_t i) {
            switch (op(i)) {
                case LOADBOOL: case JMP: case EQ: case LT: case LE: case TEST: case TESTSET:
                case FORLOOP: case FORPREP: case TFORLOOP: return true;
                default: return false;
            }
        });
        if (has_jumps || std::find(f.constants.begin(), f.constants.end(), Constant {std::string(function)}) !=
                             f.constants.end()) {
            throw Error("Lua handler is not stock");
        }
        const std::uint32_t base = f.max_stack;
        const auto          n    = static_cast<std::uint32_t>(args.size());
        if (base + 2 + n > 250) {
            throw Error("Lua stack too large");
        }
        std::vector<std::uint32_t> insert {
            make_abc(GETTABLE, base + 1, 0, k_rk | constant(f, std::string(entity))),
            make_abc(TEST, base + 1, 0, 0), // nil entity: take the jump over the call
            make_asbx(JMP, 0, static_cast<std::int32_t>(2 + n)),
            make_abx(GETGLOBAL, base, constant(f, std::string(function))),
        };
        for (std::uint32_t i = 0; i < n; ++i) {
            insert.push_back(make_abx(LOADK, base + 2 + i, constant(f, args[i])));
        }
        insert.push_back(make_abc(CALL, base, 2 + n, 1));

        constexpr std::int32_t at    = 1;
        const auto             added = static_cast<std::int32_t>(insert.size());
        f.code.insert(f.code.begin() + at, insert.begin(), insert.end());
        if (!f.line_info.empty()) {
            const auto line = f.line_info.size() > at ? f.line_info[at] : f.line_info.back();
            f.line_info.insert(f.line_info.begin() + at, insert.size(), line);
        }
        for (auto &v : f.locals) {
            v.start += v.start >= at ? added : 0;
            v.end += v.end >= at ? added : 0;
        }
        f.max_stack = static_cast<std::uint8_t>(base + 2 + n);
    }
} // namespace gamedata::lua
