#include "gamedata/edits.hpp"

#include <cmath>
#include <cstring>

#include <algorithm>
#include <array>
#include <charconv>
#include <limits>
#include <set>

#include "gamedata/lua_bytecode.hpp"

namespace gamedata {
    namespace {
        const Bytes k_sentinel {0xFF};

        auto hex32(std::string_view text) -> std::uint32_t {
            std::uint32_t value = 0;
            const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
            if (ec != std::errc {} || end != text.data() + text.size()) {
                throw Error("Invalid hex key " + std::string(text));
            }
            return value;
        }

        // Node.from_json: {"name": hex, "fields": {hex: hex}, "children": [...]}.
        auto node_from_json(const json::Value &value) -> Node {
            Node node;
            node.name = hex32(value["name"].str());
            for (const auto &[key, field] : value["fields"].object()) {
                node.fields.emplace_back(hex32(key), from_hex(field.str()));
            }
            for (const auto &child : value["children"].array()) {
                node.children.push_back(node_from_json(child));
            }
            return node;
        }

        auto by_name(std::vector<Node> &nodes, std::string_view field, std::string_view where)
            -> std::map<std::string, Node *> {
            std::map<std::string, Node *> out;
            for (auto &node : nodes) {
                const auto *raw = node.field(field);
                if (raw == nullptr || raw->empty() || raw->back() != 0) {
                    continue;
                }
                const auto name = node.string(field);
                if (!out.emplace(name, &node).second) {
                    throw Error("Duplicate " + name + " in " + std::string(where));
                }
            }
            return out;
        }

        auto find(std::map<std::string, Node *> &map, const std::string &name, std::string_view what)
            -> Node & {
            const auto it = map.find(name);
            if (it == map.end()) {
                throw Error("Missing " + std::string(what) + " " + name);
            }
            return *it->second;
        }

        void set_float(Node &node, std::string_view field, double stock, double patched,
                       const std::string &where) {
            auto *value = node.field(field);
            if (value == nullptr || *value != f32(static_cast<float>(stock))) {
                throw Error(where + "/" + std::string(field) +
                            " is not stock; remove other data mods or restore the original "
                            "patch1 files");
            }
            *value = f32(static_cast<float>(patched));
        }

        auto read_vec3(const Bytes *value) -> std::array<float, 3> {
            if (value == nullptr || value->size() != 12) {
                throw Error("Expected a position");
            }
            std::array<float, 3> out {};
            std::memcpy(out.data(), value->data(), 12);
            return out;
        }

        auto distance(const std::array<float, 3> &a, const std::array<float, 3> &b) -> double {
            const double dx = a[0] - b[0];
            const double dy = a[1] - b[1];
            const double dz = a[2] - b[2];
            return std::sqrt(dx * dx + dy * dy + dz * dz);
        }

        // ---- towers (build_towers) ----------------------------------------------

        constexpr auto k_world  = "worlds/windy_city/generated/wlu/wlu_data_world.xml.data.fcb";
        constexpr auto k_icons  = "generated/databases/generic/mapicondescription.lib";
        constexpr auto k_static = "worlds/windy_city/generated/objectstaticdata.obj";

        void build_towers(const json::Value &spec, const Reader &read, Replacements &out) {
            BinaryObject world(read(k_world));
            BinaryObject icons(read(k_icons));
            BinaryObject metadata(read(k_static));

            auto                 &entities = world.root.child("Entities").children;
            std::set<Bytes>       ids;
            std::set<Bytes>       names;
            for (const auto &n : entities) {
                if (const auto *v = n.field("disEntityId")) {
                    ids.insert(*v);
                }
                if (const auto *v = n.field("hidName")) {
                    names.insert(*v);
                }
            }
            if (names.contains(text("TonkaPatch.TowerFastTravel.v1"))) {
                throw Error("Tower data is already in patch1; restore the original patch1 files");
            }
            if (names.contains(text("Tower_PSQ_1"))) {
                throw Error("Living City tower markers already exist; do not use both tower "
                            "implementations");
            }
            std::vector<Node> additions;
            for (const auto *list : {&spec["entities"], &spec["arrival_triggers"]}) {
                for (const auto &n : list->array()) {
                    additions.push_back(node_from_json(n));
                }
            }
            for (const auto &entity : additions) {
                const auto *ident = entity.field("disEntityId");
                if (ident == nullptr || !ids.insert(*ident).second) {
                    throw Error("Tower entity ID conflicts with the baseline");
                }
                entities.push_back(entity);
            }

            std::set<Bytes> keys;
            for (const auto &n : icons.root.children) {
                if (const auto *v = n.field("hidKey")) {
                    keys.insert(*v);
                }
            }
            for (const auto &r : spec["records"].array()) {
                auto node = node_from_json(r);
                if (!keys.insert(*node.field("hidKey")).second) {
                    throw Error("Tower map-icon key conflicts with the baseline");
                }
                icons.root.children.push_back(std::move(node));
            }

            std::set<Bytes> existing;
            for (const auto &n : metadata.root.children) {
                if (n.name == crc("CStationMetadata")) {
                    if (const auto *v = n.field("sNameAsString")) {
                        existing.insert(*v);
                    }
                }
            }
            std::vector<Node> stations;
            for (const auto &s : spec["stations"].array()) {
                auto node = node_from_json(s);
                if (existing.contains(*node.field("sNameAsString"))) {
                    throw Error("Tower arrival metadata already exists in the baseline");
                }
                stations.push_back(node);
                metadata.root.children.push_back(std::move(node));
            }

            // Native fast travel snaps to the closest station of any type. Check the
            // merged table, including existing train stations and hideouts.
            std::vector<const Node *> all;
            for (const auto &n : metadata.root.children) {
                if (n.name == crc("CStationMetadata")) {
                    all.push_back(&n);
                }
            }
            const auto &towers = spec["towers"].array();
            if (towers.size() != stations.size()) {
                throw Error("Tower and station counts differ");
            }
            for (std::size_t i = 0; i < towers.size(); ++i) {
                const auto id = towers[i]["entity"].integer();
                const Node *marker = nullptr;
                for (const auto &a : additions) {
                    std::uint64_t value = 0;
                    const auto   *raw   = a.field("disEntityId");
                    if (raw != nullptr && raw->size() == 8) {
                        std::memcpy(&value, raw->data(), 8);
                    }
                    if (value == id) {
                        marker = &a;
                    }
                }
                if (marker == nullptr) {
                    throw Error("Tower marker missing from the spec");
                }
                const auto  position = read_vec3(marker->field("hidPos"));
                const Node *nearest  = nullptr;
                double      best     = std::numeric_limits<double>::infinity();
                for (const auto *n : all) {
                    const auto d = distance(position, read_vec3(n->field("hidPosition")));
                    if (d < best) {
                        best    = d;
                        nearest = n;
                    }
                }
                if (nearest == nullptr || !(*nearest == stations[i])) {
                    throw Error("A tower would travel to another station");
                }
            }
            out[k_world]  = world.serialize();
            out[k_icons]  = icons.serialize();
            out[k_static] = metadata.serialize();
        }

        // ---- events (patch_events) ----------------------------------------------

        void build_events(const json::Value &spec, const Reader &read, Replacements &out) {
            const auto  &name = spec["resource"].str();
            BinaryObject manager(read(name));
            BinaryObject library(read(spec["library"].str()));
            auto         records = by_name(library.root.children, "text_hidName", "strikingevent.lib");
            const auto   key     = [&](const std::string &event) -> Bytes {
                return *find(records, event, "striking event").field("hidKey");
            };
            const auto event = crc("strikingeventStrikingEvent");

            auto &scale = manager.root.child("TimeScale");
            for (const auto &[field, values] : spec["time_scale"].object()) {
                set_float(scale, field, values[0].number(), values[1].number(), "TimeScale");
            }
            auto groups = by_name(manager.root.child("UpdateGroups").children, "text_sGroupName",
                                  "UpdateGroups");
            std::set<std::string> expected;
            for (const auto &[group, _] : spec["groups"].object()) {
                expected.insert(group);
            }
            std::set<std::string> actual;
            for (const auto &[group, _] : groups) {
                actual.insert(group);
            }
            if (actual != expected) {
                throw Error("Unexpected striking-event groups");
            }
            std::map<std::string, Node> stock_cooldowns;
            for (auto &[group, node] : groups) {
                stock_cooldowns.emplace(group, node->child("CoolDown"));
            }
            for (const auto &[group_name, edit] : spec["groups"].object()) {
                auto &group = *groups.at(group_name);
                auto &list  = group.child("StrikingEventsList");
                std::vector<Bytes> current;
                for (const auto &c : list.children) {
                    const auto *v = c.field(event);
                    current.push_back(v != nullptr ? *v : Bytes {});
                }
                std::vector<Bytes> stock;
                for (const auto &e : edit["stock"].array()) {
                    stock.push_back(key(e.str()));
                }
                stock.push_back(k_sentinel);
                if (current != stock) {
                    throw Error("Striking-event group " + group_name +
                                " is not stock; restore the original patch1 files");
                }
                list.children.clear();
                for (const auto &e : edit["events"].array()) {
                    list.children.push_back(Node {event, {{event, key(e.str())}}, {}});
                }
                list.children.push_back(Node {event, {{event, k_sentinel}}, {}});
                if (edit.has("cooldown_from")) {
                    group.child("CoolDown") = stock_cooldowns.at(edit["cooldown_from"].str());
                }
            }
            out[name] = manager.serialize();
        }

        // ---- density (patch_density) --------------------------------------------

        void build_density(const json::Value &spec, const Reader &read, Replacements &out) {
            const auto  &name = spec["resource"].str();
            BinaryObject obj(read(name));
            auto         records = by_name(obj.root.children, "text_hidName", name);
            const auto  &fields  = spec["fields"].array();
            for (const auto &[record, values] : spec["records"].object()) {
                auto &node = find(records, record, "density record");
                for (std::size_t i = 0; i < fields.size(); ++i) {
                    set_float(node, fields[i].str(), values[0][i].number(), values[1][i].number(),
                              record);
                }
            }
            out[name] = obj.serialize();
        }

        // ---- System Keys (patch_system_keys, unlock_system_key) -----------------

        void build_system_keys(const json::Value &spec, const Reader &read, Replacements &out) {
            const auto  &name       = spec["resource"].str();
            const auto  &items_name = spec["items"].str();
            const auto  &item_name  = spec["item"].str();
            BinaryObject shops_obj(read(name));
            BinaryObject items(read(items_name));
            BinaryObject access(read(spec["access"].str()));

            auto       library = by_name(items.root.children, "text_hidName", "items.lib");
            auto      &item    = find(library, item_name, "item");
            const auto key     = *item.field("hidKey");
            const auto item_field = crc("itemsItem");

            auto shops = by_name(shops_obj.root.children, "text_hidName", name);
            for (const auto &record : spec["records"].array()) {
                auto &shop      = find(shops, record.str(), "shop");
                auto &inventory = shop.child("InventoryItems").children;
                std::vector<Bytes> values;
                for (const auto &c : inventory) {
                    const auto *v = c.field(item_field);
                    values.push_back(v != nullptr ? *v : Bytes {});
                }
                if (std::ranges::find(values, key) != values.end()) {
                    throw Error(record.str() + " already sells " + item_name +
                                "; restore the original patch1 files");
                }
                if (values.empty() || values.back() != k_sentinel) {
                    throw Error(record.str() + " inventory has no end marker");
                }
                inventory.insert(inventory.end() - 1, Node {crc("Item"), {{item_field, key}}, {}});
            }

            // The item is locked in shops until Bad Blood's Militia1 perk is earned.
            auto  perks = by_name(access.root.children, "text_hidName", "accessid.lib");
            auto &lock_record = find(perks, spec["shop_lock"].str(), "access ID");
            auto &shop        = item.child("ItemDescriptor").child("ShopProperties");
            auto *lock        = shop.field("accessidAccessIdToLockItemInShop");
            if (lock == nullptr || *lock != *lock_record.field("hidKey")) {
                throw Error(item_name + " shop lock is not stock; restore the original patch1 files");
            }
            *lock = k_sentinel;

            out[name]       = shops_obj.serialize();
            out[items_name] = items.serialize();
        }

        // ---- ragdoll (patch_ragdoll) --------------------------------------------

        void build_ragdoll(const json::Value &spec, const Reader &read, Replacements &out) {
            const auto  &name = spec["resource"].str();
            BinaryObject obj(read(name));
            auto         records = by_name(obj.root.children, "text_hidName", name);
            auto &knots = find(records, spec["record"].str(), "curve").child("curveCurve").child("Knots").children;
            for (const auto &[index, values] : spec["knots"].object()) {
                const auto i = static_cast<std::size_t>(std::stoul(index));
                if (i >= knots.size()) {
                    throw Error("Missing ragdoll curve knot");
                }
                auto *value = knots[i].field("Value");
                if (value == nullptr || value->size() != 16) {
                    throw Error("Unexpected ragdoll knot value");
                }
                const auto stock = f32(static_cast<float>(values[0].number()));
                if (!std::equal(stock.begin(), stock.end(), value->begin() + 4)) {
                    throw Error("Ragdoll curve knot " + index +
                                " is not stock; restore the original patch1 files");
                }
                const auto patched = f32(static_cast<float>(values[1].number()));
                std::copy(patched.begin(), patched.end(), value->begin() + 4);
            }
            out[name] = obj.serialize();
        }

        // ---- stealth walk (patch_stealth_walk) ----------------------------------

        auto array(const Node &node, std::string_view field) -> std::vector<std::uint32_t> {
            const auto *value = node.field(field);
            if (value == nullptr || value->size() < 4) {
                throw Error("Missing array " + std::string(field));
            }
            const auto count = u32(*value, 0);
            if (value->size() != 4 + std::size_t {count} * 4) {
                throw Error("Bad array " + std::string(field));
            }
            std::vector<std::uint32_t> out(count);
            std::memcpy(out.data(), value->data() + 4, std::size_t {count} * 4);
            return out;
        }

        void build_stealth_walk(const json::Value &spec, const Reader &read, Replacements &out) {
            const auto &name = spec["resource"].str();
            auto        data = read(name);
            if (data.size() < 12) {
                throw Error("Unexpected combined move file layout");
            }
            const auto move_size = u32(data, 4);
            const auto fcb_size  = u32(data, 8);
            if (std::size_t {12} + move_size + fcb_size != data.size()) {
                throw Error("Unexpected combined move file layout");
            }
            BinaryObject obj(std::span(data).subspan(12 + std::size_t {move_size}));
            auto        &root  = obj.root;
            auto        &info  = root.child("PerMoveResourceInfo");
            const auto   sizes = array(info, "sizes");
            const auto   roots = array(info, "rootNodeIds");
            if (sizes.size() != roots.size()) {
                throw Error("Move resource tables differ in length");
            }
            std::map<std::uint32_t, std::vector<std::uint64_t>> starts;
            std::uint64_t                                       offset = 0;
            for (std::size_t i = 0; i < sizes.size(); ++i) {
                starts[roots[i]].push_back(offset);
                offset += sizes[i];
            }
            if (offset != move_size) {
                throw Error("Move resource sizes do not cover the move data");
            }
            auto      &fixups  = root.child("PMSVALUEPARAM_FIXUPS");
            const auto offsets = array(fixups, "offsetsArray");
            const auto stock   = hex32(spec["hash"][0].str());
            const auto patched = hex32(spec["hash"][1].str());
            const auto at      = static_cast<std::uint32_t>(spec["offset"].integer());

            std::vector<std::size_t> indices;
            for (const auto &move : spec["moves"].array()) {
                const auto it = starts.find(hex32(move.str()));
                if (it == starts.end() || it->second.size() != 1) {
                    throw Error("Expected one move " + move.str());
                }
                std::vector<std::size_t> found;
                for (std::size_t i = 0; i < offsets.size(); ++i) {
                    if (offsets[i] == it->second[0] + at) {
                        found.push_back(i);
                    }
                }
                if (found.size() != 1) {
                    throw Error("Expected one PMS fixup in move " + move.str());
                }
                indices.push_back(found[0]);
            }
            bool known = false;
            for (const auto &c : root.child("PMSVALUEPARAM_VALUES").children) {
                const auto *v = c.field("hash");
                known         = known || (v != nullptr && *v == le32(patched));
            }
            if (!known) {
                throw Error("HeadFacingDiff is not a known PMS value");
            }
            const auto &hashes = *fixups.field("hashesArray");
            for (const auto i : indices) {
                if (u32(hashes, 4 + i * 4) != stock) {
                    throw Error("Stealth walk fixup is not stock; restore the original patch1 files");
                }
            }
            // Swap the hashes in place: re-serializing the 6 MB object would not
            // reproduce the stock layout byte for byte.
            const auto location = std::search(data.begin(), data.end(), hashes.begin(), hashes.end());
            if (location == data.end() ||
                std::search(location + 1, data.end(), hashes.begin(), hashes.end()) != data.end()) {
                throw Error("Cannot locate the PMS fixup hashes uniquely");
            }
            const auto base = static_cast<std::size_t>(location - data.begin());
            for (const auto i : indices) {
                put_u32(data, base + 4 + i * 4, patched);
            }
            out[name] = std::move(data);
        }

        // ---- phone zoom-out (Deebz__'s Phone Zoom Animation Fix) ----------------

        void build_phone_zoom(const json::Value &spec, const Reader &read, Replacements &out) {
            const auto &name   = spec["resource"].str();
            const auto  stock  = read(name);
            auto        source = read(spec["source"].str());
            const auto  crc32  = [](const Bytes &data) {
                return crc(std::string_view(reinterpret_cast<const char *>(data.data()), data.size()));
            };
            if (crc32(stock) != hex32(spec["crc"][0].str())) {
                throw Error("The loading-ending video is not stock; restore the original patch1 files");
            }
            if (crc32(source) != hex32(spec["crc"][1].str())) {
                throw Error("Unexpected loading video " + spec["source"].str());
            }
            out[name] = std::move(source);
        }

        // ---- puddle ripples (miru's water puddles fix) --------------------------

        void build_puddle_ripples(const json::Value &spec, const Reader &read, Replacements &out) {
            for (const auto &resource : spec["resources"].array()) {
                const auto &name = resource.str();
                auto        data = read(name);
                if (data.size() != static_cast<std::size_t>(spec["size"].integer())) {
                    throw Error("Unexpected puddle material layout in " + name);
                }
                for (const auto &patch : spec["patches"].array()) {
                    const auto at = static_cast<std::size_t>(patch["offset"].integer());
                    if (u32(data, at - 4) != hex32(patch["param"].str())) {
                        throw Error("Unexpected puddle material layout in " + name);
                    }
                    if (u32(data, at) != static_cast<std::uint32_t>(patch["stock"].integer())) {
                        throw Error("Puddle material is not stock; restore the original patch1 files");
                    }
                    put_u32(data, at, static_cast<std::uint32_t>(patch["patched"].integer()));
                }
                out[name] = std::move(data);
            }
        }

        // ---- takedown depth of field (HeySlickThatsMe) --------------------------

        void build_takedown_dof(const json::Value &spec, const Reader &read, Replacements &out) {
            const auto  &name = spec["resource"].str();
            BinaryObject obj(read(name));
            auto         records = by_name(obj.root.children, "text_hidName", name);
            for (const auto &[record, paths] : spec["records"].object()) {
                auto &root = find(records, record, "camera framing");
                for (const auto &[path, fields] : paths.object()) {
                    Node       *node = &root;
                    std::size_t from = 0;
                    while (from <= path.size()) {
                        const auto to = std::min(path.find('/', from), path.size());
                        node          = &node->child(std::string_view(path).substr(from, to - from));
                        from          = to + 1;
                    }
                    for (const auto &[field, values] : fields.object()) {
                        auto *value = node->field(field);
                        if (value == nullptr) {
                            throw Error("Missing " + field + " in camera framing " + record);
                        }
                        if (*value != from_hex(values[0].str())) {
                            throw Error("Camera framing " + record +
                                        " is not stock; restore the original patch1 files");
                        }
                        *value = from_hex(values[1].str());
                    }
                }
            }
            out[name] = obj.serialize();
        }

        // ---- Bedbug floor (Shev's fix from Living_City) --------------------------

        void build_bedbug_floor(const json::Value &spec, const Reader &read, Replacements &out) {
            const auto &name  = spec["resource"].str();
            const auto  stock = read(name);
            const auto  crc32 = [](const Bytes &data) {
                return crc(std::string_view(reinterpret_cast<const char *>(data.data()), data.size()));
            };
            if (crc32(stock) != hex32(spec["crc"][0].str())) {
                throw Error("The Not a Job for Tyrone mission script is not stock; restore the original patch1 files");
            }
            auto script = lua::load(stock);
            std::vector<float> position;
            for (const auto &v : spec["position"].array()) {
                position.push_back(static_cast<float>(v.number()));
            }
            lua::add_entity_call(lua::export_function(script, spec["function"].str()),
                                 "SetEntityPosition", spec["entity"].str(), position);
            auto patched = lua::save(script);
            if (crc32(patched) != hex32(spec["crc"][1].str())) {
                throw Error("Unexpected result patching the Not a Job for Tyrone mission script");
            }
            out[name] = std::move(patched);
        }

    } // namespace

    auto Features::names() const -> std::vector<std::string> {
        std::vector<std::string> out;
        const std::array<std::pair<bool, const char *>, 12> all {{{towers, "towers"},
                                                                 {events, "events"},
                                                                 {parked_cars, "parked-cars"},
                                                                 {civilians, "civilians"},
                                                                 {traffic, "traffic"},
                                                                 {system_keys, "system-keys"},
                                                                 {ragdoll, "ragdoll"},
                                                                 {stealth_walk, "stealth-walk"},
                                                                 {phone_zoom, "phone-zoom"},
                                                                 {puddle_ripples, "puddle-ripples"},
                                                                 {takedown_dof, "takedown-dof"},
                                                                 {bedbug_floor, "bedbug-floor"}}};
        for (const auto &[on, name] : all) {
            if (on) {
                out.emplace_back(name);
            }
        }
        return out;
    }

    void build_edits(const Features &features, const json::Value &towers,
                     const json::Value &tuning, const Reader &read, Replacements &out) {
        if (features.towers) {
            build_towers(towers, read, out);
        }
        if (features.events) {
            build_events(tuning["events"], read, out);
        }
        const auto &density = tuning["density"];
        if (features.parked_cars) {
            build_density(density["parked-cars"], read, out);
        }
        if (features.civilians) {
            build_density(density["civilians"], read, out);
        }
        if (features.traffic) {
            build_density(density["traffic"], read, out);
        }
        if (features.system_keys) {
            build_system_keys(tuning["system_keys"], read, out);
        }
        if (features.ragdoll) {
            build_ragdoll(tuning["ragdoll"], read, out);
        }
        if (features.stealth_walk) {
            build_stealth_walk(tuning["stealth_walk"], read, out);
        }
        if (features.phone_zoom) {
            build_phone_zoom(tuning["phone_zoom"], read, out);
        }
        if (features.puddle_ripples) {
            build_puddle_ripples(tuning["puddle_ripples"], read, out);
        }
        if (features.takedown_dof) {
            build_takedown_dof(tuning["takedown_dof"], read, out);
        }
        if (features.bedbug_floor) {
            build_bedbug_floor(tuning["bedbug_floor"], read, out);
        }
    }
} // namespace gamedata
