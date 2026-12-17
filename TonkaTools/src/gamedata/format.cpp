#include "gamedata/format.hpp"

#include <cstring>

#include <algorithm>
#include <array>
#include <map>

namespace gamedata {
    namespace {
        constexpr auto k_crc_table = [] {
            std::array<std::uint32_t, 256> table {};
            for (std::uint32_t i = 0; i < 256; ++i) {
                std::uint32_t c = i;
                for (int k = 0; k < 8; ++k) {
                    c = (c & 1) != 0 ? 0xEDB88320U ^ (c >> 1) : c >> 1;
                }
                table[i] = c;
            }
            return table;
        }();

        constexpr std::uint16_t k_v3 = 3;
        constexpr std::uint16_t k_v5 = 0x4005;

        class Reader {
          public:
            Reader(std::span<const std::uint8_t> data, std::uint16_t format)
                : data_(data), format_(format) {}

            auto indexed(std::size_t offset) -> Node {
                pos_ = offset;
                indexed_ = true;
                return node();
            }

            auto node(unsigned depth = 0, std::vector<std::size_t> *starts = nullptr) -> Node {
                if (depth > 128) throw Error("Entity nesting too deep");
                const auto start         = pos_;
                if (depth == 2 && starts) starts->push_back(start);
                const auto [count, ref] = descriptor();
                if (ref) {
                    if (format_ == k_v5) {
                        // An indexed subtree may refer to data before its own start.
                        if (indexed_) {
                            if (!count || count > start - 16) throw Error("Bad entity reference");
                            const auto saved = pos_;
                            pos_ = start - count;
                            auto copy = node(depth + 1);
                            pos_ = saved;
                            return copy;
                        }
                        const auto it = offsets_.find(start - count);
                        if (it == offsets_.end()) {
                            throw Error("Invalid object reference");
                        }
                        return refs_.at(it->second);
                    }
                    return refs_.at(count);
                }
                Node result;
                result.name       = take_u32();
                const auto index  = refs_.size();
                if (!indexed_) {
                    offsets_[start] = index;
                    refs_.emplace_back();
                }
                if (format_ == k_v3) {
                    const auto [fields, fields_ref] = descriptor();
                    if (fields_ref) {
                        throw Error("Unexpected v3 property-list reference");
                    }
                    for (std::size_t i = 0; i < fields; ++i) {
                        const auto key = take_u32();
                        result.fields.emplace_back(key, value());
                    }
                } else {
                    const auto two   = take(2);
                    const auto size  = static_cast<std::size_t>(two[0] | (two[1] << 8));
                    const auto begin = pos_;
                    const auto end   = begin + size;
                    auto [fields, fields_ref] = descriptor();
                    const auto saved          = pos_;
                    if (fields_ref) {
                        if (fields > begin - 16) throw Error("Bad property list reference");
                        pos_                      = begin - fields;
                        const auto [real, nested] = descriptor();
                        if (nested) {
                            throw Error("Nested property-list reference");
                        }
                        fields = real;
                    }
                    if (fields > size) throw Error("Invalid property count");
                    std::vector<std::uint32_t> keys(fields);
                    for (auto &key : keys) {
                        key = take_u32();
                    }
                    if (data_[begin] == 254) {
                        pos_ = saved;
                    }
                    for (const auto key : keys) {
                        result.fields.emplace_back(key, value());
                    }
                    if (pos_ != end) {
                        throw Error("Property-block length mismatch");
                    }
                }
                if (count > (data_.size()-pos_)/4) throw Error("Invalid child count");
                result.children.reserve(count);
                for (std::size_t i = 0; i < count; ++i) {
                    result.children.push_back(node(depth+1, starts));
                }
                if (!indexed_) refs_[index] = result;
                return result;
            }

            [[nodiscard]] auto position() const -> std::size_t {
                return pos_;
            }

          private:
            auto take(std::size_t size) -> std::span<const std::uint8_t> {
                if (pos_ + size > data_.size()) {
                    throw Error("Truncated binary object");
                }
                const auto out = data_.subspan(pos_, size);
                pos_ += size;
                return out;
            }
            auto take_u32() -> std::uint32_t {
                return u32(take(4), 0);
            }
            auto descriptor() -> std::pair<std::size_t, bool> {
                const auto code = take(1)[0];
                if (code < 254) {
                    return {code, false};
                }
                const auto    bytes = take(format_ == k_v5 ? 3 : 4);
                std::uint32_t value = 0;
                for (std::size_t i = 0; i < bytes.size(); ++i) {
                    value |= static_cast<std::uint32_t>(bytes[i]) << (8 * i);
                }
                return {value, code == 254};
            }
            auto value(unsigned depth = 0) -> Bytes {
                const auto start         = pos_;
                const auto [size, ref] = descriptor();
                if (!ref) {
                    const auto bytes = take(size);
                    return {bytes.begin(), bytes.end()};
                }
                const auto saved = pos_;
                if (!size || depth > 128 || size > start || start - size < 16) {
                    throw Error("Invalid property reference");
                }
                pos_        = start - size;
                auto result = value(depth+1);
                pos_        = saved;
                return result;
            }

            std::span<const std::uint8_t>         data_;
            std::uint16_t                         format_;
            std::size_t                           pos_ = 16;
            bool                                  indexed_ = false;
            std::vector<Node>                     refs_;
            std::map<std::size_t, std::size_t>    offsets_;
        };

        void descriptor(Bytes &out, std::size_t value, std::uint16_t format) {
            if (value < 254) {
                out.push_back(static_cast<std::uint8_t>(value));
                return;
            }
            out.push_back(0xFF);
            const int wide = format == k_v5 ? 3 : 4;
            for (int i = 0; i < wide; ++i) {
                out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
            }
        }

        void append(Bytes &out, const Bytes &value) {
            out.insert(out.end(), value.begin(), value.end());
        }

        void emit(Bytes &out, const Node &node, std::uint16_t format, std::size_t &objects,
                  std::size_t &values, std::vector<std::size_t> *starts = nullptr, unsigned depth = 0) {
            if (depth == 2 && starts) starts->push_back(out.size());
            ++objects;
            values += node.fields.size();
            descriptor(out, node.children.size(), format);
            append(out, le32(node.name));
            if (format == k_v3) {
                descriptor(out, node.fields.size(), format);
                for (const auto &[key, value] : node.fields) {
                    append(out, le32(key));
                    descriptor(out, value.size(), format);
                    append(out, value);
                }
            } else {
                Bytes attrs;
                descriptor(attrs, node.fields.size(), format);
                for (const auto &[key, value] : node.fields) {
                    append(attrs, le32(key));
                }
                for (const auto &[key, value] : node.fields) {
                    descriptor(attrs, value.size(), format);
                    append(attrs, value);
                }
                if (attrs.size() > 32767) {
                    throw Error("Property block exceeds signed 16-bit size");
                }
                out.push_back(static_cast<std::uint8_t>(attrs.size()));
                out.push_back(static_cast<std::uint8_t>(attrs.size() >> 8));
                append(out, attrs);
            }
            for (const auto &child : node.children) {
                emit(out, child, format, objects, values, starts, depth+1);
            }
        }
    } // namespace

    auto crc(std::string_view text) -> std::uint32_t {
        std::uint32_t c = 0xFFFFFFFFU;
        for (const char ch : text) {
            c = k_crc_table[(c ^ static_cast<std::uint8_t>(ch)) & 0xFF] ^ (c >> 8);
        }
        return c ^ 0xFFFFFFFFU;
    }

    auto path_hash(std::string_view path) -> std::uint32_t {
        std::uint64_t value = 0xCBF29CE484222325ULL;
        for (char ch : path) {
            if (ch == '/') {
                ch = '\\';
            } else if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
            value = (value * 0x100000001B3ULL) ^ static_cast<std::uint8_t>(ch);
        }
        auto low = static_cast<std::uint32_t>(value);
        return low >> 16 == 0xFFFF ? low & ~0x10000U : low;
    }

    auto u32(std::span<const std::uint8_t> data, std::size_t at) -> std::uint32_t {
        if (at + 4 > data.size()) {
            throw Error("Truncated 32-bit value");
        }
        std::uint32_t value;
        std::memcpy(&value, data.data() + at, 4);
        return value;
    }

    void put_u32(Bytes &data, std::size_t at, std::uint32_t value) {
        if (at + 4 > data.size()) {
            throw Error("32-bit write out of range");
        }
        std::memcpy(data.data() + at, &value, 4);
    }

    auto le32(std::uint32_t value) -> Bytes {
        Bytes out(4);
        std::memcpy(out.data(), &value, 4);
        return out;
    }

    auto f32(float value) -> Bytes {
        Bytes out(4);
        std::memcpy(out.data(), &value, 4);
        return out;
    }

    auto as_f32(const Bytes &value) -> float {
        if (value.size() != 4) {
            throw Error("Expected a 32-bit float");
        }
        float out;
        std::memcpy(&out, value.data(), 4);
        return out;
    }

    auto from_hex(std::string_view hex) -> Bytes {
        const auto nibble = [](char c) -> int {
            if (c >= '0' && c <= '9') {
                return c - '0';
            }
            if (c >= 'a' && c <= 'f') {
                return c - 'a' + 10;
            }
            if (c >= 'A' && c <= 'F') {
                return c - 'A' + 10;
            }
            throw Error("Invalid hex digit");
        };
        if (hex.size() % 2 != 0) {
            throw Error("Odd-length hex string");
        }
        Bytes out(hex.size() / 2);
        for (std::size_t i = 0; i < out.size(); ++i) {
            out[i] = static_cast<std::uint8_t>((nibble(hex[2 * i]) << 4) | nibble(hex[2 * i + 1]));
        }
        return out;
    }

    auto text(std::string_view value) -> Bytes {
        Bytes out(value.begin(), value.end());
        out.push_back(0);
        return out;
    }

    auto Node::field(std::uint32_t key) const -> const Bytes * {
        for (const auto &[k, v] : fields) {
            if (k == key) {
                return &v;
            }
        }
        return nullptr;
    }

    auto Node::field(std::uint32_t key) -> Bytes * {
        for (auto &[k, v] : fields) {
            if (k == key) {
                return &v;
            }
        }
        return nullptr;
    }

    void Node::set(std::uint32_t key, Bytes value) {
        if (auto *existing = field(key)) {
            *existing = std::move(value);
        } else {
            fields.emplace_back(key, std::move(value));
        }
    }

    auto Node::child(std::string_view child_name) -> Node & {
        const auto key   = crc(child_name);
        Node      *found = nullptr;
        for (auto &c : children) {
            if (c.name == key) {
                if (found != nullptr) {
                    throw Error("Expected one " + std::string(child_name) + ", found several");
                }
                found = &c;
            }
        }
        if (found == nullptr) {
            throw Error("Expected one " + std::string(child_name) + ", found none");
        }
        return *found;
    }

    auto Node::string(std::string_view key) const -> std::string {
        const auto *value = field(key);
        if (value == nullptr || value->empty() || value->back() != 0) {
            return {};
        }
        return {value->begin(), value->end() - 1};
    }

    // Field order does not matter, as for the Python reference's dicts.
    auto Node::operator==(const Node &other) const -> bool {
        if (name != other.name || fields.size() != other.fields.size() ||
            children != other.children) {
            return false;
        }
        return std::ranges::all_of(fields, [&](const auto &f) -> bool {
            const auto *v = other.field(f.first);
            return v != nullptr && *v == f.second;
        });
    }

    BinaryObject::BinaryObject(std::span<const std::uint8_t> data) {
        if (data.size() >= 16 && std::memcmp(data.data(), "ESAB", 4) == 0) {
            prefix_.assign(data.begin(), data.begin() + 16);
            data          = data.subspan(16);
            const auto sz = u32(prefix_, 4);
            if (data.size() < sz || data.size() - sz >= 4 ||
                std::any_of(data.begin() + sz, data.end(), [](auto b) { return b != 0; })) {
                throw Error("Invalid WLU payload size/padding");
            }
            data = data.first(sz);
        }
        if (data.size() < 16 || std::memcmp(data.data(), "nbCF", 4) != 0) {
            throw Error("Not a supported binary object");
        }
        format_ = static_cast<std::uint16_t>(data[4] | (data[5] << 8));
        flags_  = static_cast<std::uint16_t>(data[6] | (data[7] << 8));
        if (format_ != k_v3 && format_ != k_v5) {
            throw Error("Unsupported binary object format");
        }
        Reader reader(data, format_);
        root            = reader.node();
        const auto rest = data.size() - reader.position();
        if (rest != 0 && !(prefix_.size() != 0 && rest < 4 &&
                           std::all_of(data.begin() + static_cast<std::ptrdiff_t>(reader.position()),
                                       data.end(),
                                       [](auto b) { return b == 0; }))) {
            throw Error("Unconsumed binary object bytes");
        }
    }

    auto sync_entities(const Bytes &stock, const Bytes &mod, const Bytes &dlc,
                       std::size_t &changed) -> Bytes {
        // The runtime index stores UID, nbCF-relative offset and two 16-bit
        // subtree counts. Only decode the requested IDs in the large city files.
        struct Library {
            std::span<const std::uint8_t> body;
            std::map<std::uint32_t, std::size_t> offsets;
            explicit Library(const Bytes &bytes) {
                const auto end = u32(bytes,0);
                if (end < 24 || end + 12ULL*u32(bytes,4) != bytes.size() ||
                    u32(bytes,8) != 0x4643626e || (u32(bytes,12)&0xffff) != k_v5)
                    throw Error("Invalid entity library");
                body = std::span(bytes).subspan(8,end-8);
                for (std::size_t i=end; i<bytes.size(); i+=12) {
                    const auto at = u32(bytes,i+4);
                    if (at<16 || at>=body.size() || !offsets.emplace(u32(bytes,i),at).second)
                        throw Error("Invalid entity index");
                }
            }
            auto get(std::uint32_t uid) const { return Reader(body,k_v5).indexed(offsets.at(uid)); }
        };
        changed = 0;
        const Library base(stock), winner(mod), original(dlc);
        Reader reader(original.body,k_v5);
        std::vector<std::size_t> starts;
        auto root = reader.node(0,&starts);
        if (starts.size()!=original.offsets.size() || reader.position()+7<original.body.size())
            throw Error("Unexpected DLC entity layout");
        std::map<std::size_t,std::uint32_t> ids;
        for (auto [uid,at]:original.offsets) ids.emplace(at,uid);
        std::vector<std::uint32_t> order;
        for (auto &group:root.children) for (auto &entity:group.children) {
            const auto uid = ids.at(starts.at(order.size()));
            order.push_back(uid);
            if (!base.offsets.contains(uid) || !winner.offsets.contains(uid) || !(entity==base.get(uid))) continue;
            auto replacement = winner.get(uid);
            if (replacement==entity) continue;
            if (replacement.name!=entity.name || replacement.children.empty() || entity.children.empty() ||
                replacement.children.front().string("hidName")!=entity.children.front().string("hidName"))
                throw Error("Mismatched entity identity");
            entity = std::move(replacement);
            ++changed;
        }
        if (!changed) return {};
        Bytes body(original.body.begin(),original.body.begin()+16);
        starts.clear();
        std::size_t objects=0, values=0;
        emit(body,root,k_v5,objects,values,&starts);
        put_u32(body,8,static_cast<std::uint32_t>(objects));
        put_u32(body,12,static_cast<std::uint32_t>(objects-1));
        if (!(BinaryObject(body).root==root)) throw Error("DLC round trip failed");
        body.resize((body.size()+7)&~std::size_t{7},0);
        Bytes result = le32(static_cast<std::uint32_t>(body.size()+8));
        append(result,le32(static_cast<std::uint32_t>(order.size())));
        append(result,body);
        const auto count = [](auto &self, const Node &n) -> std::size_t {
            std::size_t total=1;
            for (const auto &child:n.children) total+=self(self,child);
            return total;
        };
        std::map<std::uint32_t,std::pair<std::size_t,std::size_t>> index;
        std::size_t i=0;
        for (const auto &group:root.children) for (const auto &entity:group.children) {
            index.emplace(order.at(i),std::pair{starts.at(i),count(count,entity)});
            ++i;
        }
        for (const auto &[uid,entry]:index) {
            const auto [offset,n]=entry;
            if (n>65535) throw Error("DLC entity too large");
            append(result,le32(uid));
            append(result,le32(static_cast<std::uint32_t>(offset)));
            append(result,le32(static_cast<std::uint32_t>(n | ((n-1)<<16))));
        }
        return result;
    }

    auto BinaryObject::serialize() const -> Bytes {
        Bytes       body;
        std::size_t objects = 0;
        std::size_t values  = 0;
        emit(body, root, format_, objects, values);
        // v3 header: object references and field count. v5: object count plus
        // root property count, then child-object count (DisruptEd convention).
        const auto first = format_ == k_v3 ? objects - 1
                                           : objects - 1 + std::max<std::size_t>(1, root.fields.size());
        const auto second = format_ == k_v3 ? values : objects - 1;
        Bytes      out {'n', 'b', 'C', 'F'};
        out.push_back(static_cast<std::uint8_t>(format_));
        out.push_back(static_cast<std::uint8_t>(format_ >> 8));
        out.push_back(static_cast<std::uint8_t>(flags_));
        out.push_back(static_cast<std::uint8_t>(flags_ >> 8));
        append(out, le32(static_cast<std::uint32_t>(first)));
        append(out, le32(static_cast<std::uint32_t>(second)));
        append(out, body);
        if (!prefix_.empty()) {
            Bytes prefixed = prefix_;
            put_u32(prefixed, 4, static_cast<std::uint32_t>(out.size()));
            append(prefixed, out);
            prefixed.resize(prefixed.size() + ((4 - prefixed.size() % 4) % 4), 0);
            out = std::move(prefixed);
        }
        // Check every opaque value and child order before delivering bytes.
        if (!(BinaryObject(out).root == root)) {
            throw Error("Binary-object round trip changed the tree");
        }
        return out;
    }
} // namespace gamedata
