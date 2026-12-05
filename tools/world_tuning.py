"""Vanilla ambient-event frequency and population density field edits.

Every edit checks the stock value first, so a baseline that another mod (or a
previous build) already changed is refused instead of silently re-patched.
"""
import copy
import json
from pathlib import Path
import struct

from watchdogs_data import BinaryObject, Node, crc

ROOT = Path(__file__).resolve().parents[1]
SPEC = ROOT/'data/world_tuning.json'
DENSITY_FEATURES = ('parked-cars', 'civilians', 'traffic')
EVENT = crc('strikingeventStrikingEvent')
SENTINEL = b'\xff'


def load_spec():
    return json.loads(SPEC.read_text())


def f32(value):
    return struct.pack('<f', value)


def text(node, field):
    value = node.fields.get(crc(field))
    return value[:-1].decode('utf-8') if value and value.endswith(b'\0') else None


def set_float(node, field, stock, patched, where):
    key = crc(field)
    if node.fields.get(key) != f32(stock):
        raise ValueError(f'{where}/{field} is not the stock value {stock}; build from the original archives')
    node.fields[key] = f32(patched)


def by_name(nodes, field, where):
    result = {}
    for node in nodes:
        name = text(node, field)
        if name is not None:
            if name in result:
                raise ValueError(f'Duplicate {name} in {where}')
            result[name] = node
    return result


def event_keys(library):
    """Map striking-event names to the hidKey values the manager lists use."""
    records = by_name(BinaryObject(library).root.children, 'text_hidName', 'strikingevent.lib')
    return {name: node.fields[crc('hidKey')] for name, node in records.items()}


def event_list(group):
    return [c.fields[EVENT] for c in group.child('StrikingEventsList').children]


def patch_events(data, library, spec):
    """Return the patched striking-event manager and a list of changed paths."""
    obj = BinaryObject(data)
    keys = event_keys(library)
    scale = obj.root.child('TimeScale')
    for field, (stock, patched) in spec['time_scale'].items():
        set_float(scale, field, stock, patched, 'TimeScale')
    groups = by_name(obj.root.child('UpdateGroups').children, 'text_sGroupName', 'UpdateGroups')
    if set(groups) != set(spec['groups']):
        raise ValueError(f'Unexpected striking-event groups: {sorted(groups)}')
    stock_cooldowns = {name: copy.deepcopy(g.child('CoolDown')) for name, g in groups.items()}
    for name, edit in spec['groups'].items():
        group = groups[name]
        missing = [e for e in edit['stock']+edit['events'] if e not in keys]
        if missing:
            raise ValueError(f'Unknown striking events: {missing}')
        if event_list(group) != [keys[e] for e in edit['stock']]+[SENTINEL]:
            raise ValueError(f'Striking-event group {name} is not stock; build from the original archives')
        group.child('StrikingEventsList').children = [
            Node(EVENT, {EVENT: value}) for value in [keys[e] for e in edit['events']]+[SENTINEL]]
        if 'cooldown_from' in edit:
            index = next(i for i, c in enumerate(group.children) if c.name == crc('CoolDown'))
            group.children[index] = copy.deepcopy(stock_cooldowns[edit['cooldown_from']])
    return obj.serialize()


def patch_density(data, spec):
    obj = BinaryObject(data)
    records = by_name(obj.root.children, 'text_hidName', spec['resource'])
    for name, (stock, patched) in spec['records'].items():
        if name not in records:
            raise ValueError(f'Missing density record {name}')
        for field, old, new in zip(spec['fields'], stock, patched):
            set_float(records[name], field, old, new, name)
    return obj.serialize()


def changed_fields(old, new, path=''):
    """List (path, field) differences between two trees with matching shape."""
    path = f'{path}/{old.name:08X}'
    if old.name != new.name or len(old.children) != len(new.children):
        return [(path, None)]
    result = [(path, k) for k in old.fields.keys() | new.fields.keys() if old.fields.get(k) != new.fields.get(k)]
    for a, b in zip(old.children, new.children):
        result += changed_fields(a, b, path)
    return result


def patch_system_keys(data, items, spec):
    """Sell the vanilla System Key in base-game pawn shops, as Bad Blood's do."""
    library = by_name(BinaryObject(items).root.children, 'text_hidName', 'items.lib')
    if spec['item'] not in library:
        raise ValueError(f'Missing item {spec["item"]}')
    key = library[spec['item']].fields[crc('hidKey')]
    item = crc('itemsItem')
    obj = BinaryObject(data)
    shops = by_name(obj.root.children, 'text_hidName', spec['resource'])
    for name in spec['records']:
        if name not in shops:
            raise ValueError(f'Missing shop {name}')
        # Template records can share one InventoryItems object; edit a copy.
        shop = shops[name]
        index = next(i for i, c in enumerate(shop.children) if c.name == crc('InventoryItems'))
        shop.children[index] = copy.deepcopy(shop.children[index])
        inventory = shop.children[index].children
        values = [c.fields.get(item) for c in inventory]
        if key in values:
            raise ValueError(f'{name} already sells {spec["item"]}; build from the original archives')
        if not values or values[-1] != SENTINEL:
            raise ValueError(f'{name} inventory has no end marker')
        inventory.insert(len(inventory)-1, Node(crc('Item'), {item: key}))
    return obj.serialize()


def patch_ragdoll(data, spec):
    """Lower the ragdoll damage curve (Deebz__'s high-framerate damage patch)."""
    obj = BinaryObject(data)
    records = by_name(obj.root.children, 'text_hidName', spec['resource'])
    if spec['record'] not in records:
        raise ValueError(f'Missing curve {spec["record"]}')
    knots = records[spec['record']].child('curveCurve').child('Knots').children
    for index, (stock, patched) in spec['knots'].items():
        knot = knots[int(index)]
        value = list(struct.unpack('<4f', knot.fields[crc('Value')]))
        if value[1] != struct.unpack('<f', f32(stock))[0]:
            raise ValueError(f'{spec["record"]} knot {index} is not stock; build from the original archives')
        value[1] = patched
        knot.fields[crc('Value')] = struct.pack('<4f', *value)
    return obj.serialize()


def array(node, field):
    value = node.fields[crc(field)]
    count, = struct.unpack_from('<I', value)
    if len(value) != 4+4*count:
        raise ValueError(f'Bad {field} array')
    return list(struct.unpack_from(f'<{count}I', value, 4))


def stealth_walk_fixups(data, spec):
    """Return (move data, FCB, [hashesArray indices]) for the stealth walk fixups."""
    _, move_size, fcb_size = struct.unpack_from('<3I', data)
    if 12+move_size+fcb_size != len(data):
        raise ValueError('Unexpected combined move file layout')
    root = BinaryObject(data[12+move_size:]).root
    info = root.child('PerMoveResourceInfo')
    sizes, roots = array(info, 'sizes'), array(info, 'rootNodeIds')
    starts, offset = {}, 0
    for size, node in zip(sizes, roots):
        starts.setdefault(node, []).append((offset, size))
        offset += size
    if offset != move_size:
        raise ValueError('Move resource sizes do not cover the move data')
    fixups = root.child('PMSVALUEPARAM_FIXUPS')
    offsets = array(fixups, 'offsetsArray')
    indices = []
    for move in spec['moves']:
        ranges = starts.get(int(move, 16), [])
        if len(ranges) != 1:
            raise ValueError(f'Expected one move {move}, found {len(ranges)}')
        start, _ = ranges[0]
        found = [i for i, o in enumerate(offsets) if o == start+spec['offset']]
        if len(found) != 1:
            raise ValueError(f'Expected one PMS fixup in move {move}')
        indices += found
    return root, fixups, indices


def patch_stealth_walk(data, spec):
    """miru's stealth walk fix: pistol/rifle stealth walks blend on head facing.

    The two hashes are swapped in place. Re-serializing the 6 MB object would
    not reproduce the stock layout byte for byte.
    """
    root, fixups, indices = stealth_walk_fixups(data, spec)
    stock, patched = (int(h, 16) for h in spec['hash'])
    values = {c.fields.get(crc('hash')) for c in root.child('PMSVALUEPARAM_VALUES').children}
    if struct.pack('<I', patched) not in values:
        raise ValueError('HeadFacingDiff is not a known PMS value')
    hashes = fixups.fields[crc('hashesArray')]
    for i in indices:
        if struct.unpack_from('<I', hashes, 4+4*i)[0] != stock:
            raise ValueError('Stealth walk fixup is not stock; build from the original archives')
    location = data.find(hashes)
    if location < 0 or data.find(hashes, location+1) >= 0:
        raise ValueError('Cannot locate the PMS fixup hashes uniquely')
    result = bytearray(data)
    for i in indices:
        struct.pack_into('<I', result, location+4+4*i, patched)
    return bytes(result)


def unlock_system_key(items, access, spec):
    """Remove the Bad Blood perk lock that hides the System Key in shops."""
    perks = by_name(BinaryObject(access).root.children, 'text_hidName', 'accessid.lib')
    if spec['shop_lock'] not in perks:
        raise ValueError(f'Missing access ID {spec["shop_lock"]}')
    lock = perks[spec['shop_lock']].fields[crc('hidKey')]
    obj = BinaryObject(items)
    library = by_name(obj.root.children, 'text_hidName', 'items.lib')
    shop = library[spec['item']].child('ItemDescriptor').child('ShopProperties')
    field = crc('accessidAccessIdToLockItemInShop')
    if shop.fields.get(field) != lock:
        raise ValueError(f'{spec["item"]} shop lock is not stock; build from the original archives')
    shop.fields[field] = SENTINEL
    return obj.serialize()
