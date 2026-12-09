"""Build the optional TonkaPatch patch1 data pair; never installs it."""
import argparse
import copy
import hashlib
import json
import math
from pathlib import Path
import shutil
import struct
import tempfile
import zlib

from watchdogs_data import Archive, BinaryObject, Node, crc, path_hash
import lua_bytecode
import world_tuning

ROOT = Path(__file__).resolve().parents[1]
WORLD = 'worlds/windy_city/generated/wlu/wlu_data_world.xml.data.fcb'
ICONS = 'generated/databases/generic/mapicondescription.lib'
STATIC = 'worlds/windy_city/generated/objectstaticdata.obj'
FEATURES = ('towers', 'events') + world_tuning.DENSITY_FEATURES + ('system-keys', 'ragdoll', 'stealth-walk', 'phone-zoom', 'puddle-ripples', 'takedown-dof', 'bedbug-floor')


def build_towers(read, replacements, sources_used):
    spec = json.loads((ROOT/'data/tower_fast_travel.json').read_text())
    world,sources_used[WORLD] = read(WORLD)
    icons,sources_used[ICONS] = read(ICONS)
    static,sources_used[STATIC] = read(STATIC)
    w,db,metadata = BinaryObject(world),BinaryObject(icons),BinaryObject(static)
    old_world,old_db,old_metadata = copy.deepcopy(w.root),copy.deepcopy(db.root),copy.deepcopy(metadata.root)
    entities = w.root.child('Entities')
    ids = {n.fields.get(crc('disEntityId')) for n in entities.children}
    names = {n.fields.get(crc('hidName')) for n in entities.children}
    if b'TonkaPatch.TowerFastTravel.v1\0' in names:
        raise ValueError('Tower data is already installed; build from the original backed-up archives')
    if b'Tower_PSQ_1\0' in names:
        raise ValueError('Living City tower markers already exist; do not install both tower implementations')
    additions = [Node.from_json(n) for n in spec['entities']+spec['arrival_triggers']]
    for entity in additions:
        ident = entity.fields[crc('disEntityId')]
        if ident in ids:
            raise ValueError('Tower entity ID conflicts with the baseline')
        ids.add(ident)
        entities.children.append(entity)
    keys = {n.fields.get(crc('hidKey')) for n in db.root.children}
    records = [Node.from_json(n) for n in spec['records']]
    for node in records:
        if node.fields[crc('hidKey')] in keys:
            raise ValueError('Tower map-icon key conflicts with the baseline')
        keys.add(node.fields[crc('hidKey')])
        db.root.children.append(node)

    stations = [Node.from_json(n) for n in spec['stations']]
    existing_stations = {n.fields.get(crc('sNameAsString')) for n in metadata.root.children
                         if n.name == crc('CStationMetadata')}
    for station in stations:
        if station.fields[crc('sNameAsString')] in existing_stations:
            raise ValueError('Tower arrival metadata already exists in the baseline')
        metadata.root.children.append(station)

    # Native fast travel snaps to the closest station of any type. Check the
    # actual merged table, including existing train stations and hideouts.
    all_stations = [n for n in metadata.root.children if n.name == crc('CStationMetadata')]
    by_id = {int.from_bytes(n.fields[crc('disEntityId')],'little'):n for n in additions}
    for tower,station in zip(spec['towers'],stations):
        position = struct.unpack('<3f',by_id[tower['entity']].fields[crc('hidPos')])
        nearest = min(all_stations,key=lambda n:math.dist(position,struct.unpack('<3f',n.fields[crc('hidPosition')])))
        if nearest is not station:
            raise ValueError(f'Tower {tower["entity"]} would travel to another station')

    # Verify append-only transformations before and after serialization.
    tower = {WORLD:w.serialize(),ICONS:db.serialize(),STATIC:metadata.serialize()}
    checked = BinaryObject(tower[WORLD]).root
    del checked.child('Entities').children[-len(additions):]
    if checked != old_world:
        raise ValueError('An existing world node changed')
    checked = BinaryObject(tower[ICONS]).root
    del checked.children[-len(records):]
    if checked != old_db:
        raise ValueError('An existing map-icon record changed')
    checked = BinaryObject(tower[STATIC]).root
    del checked.children[-len(stations):]
    if checked != old_metadata:
        raise ValueError('An existing static metadata record changed')
    replacements.update(tower)
    return {'added_entities':len(additions),'added_map_records':len(records),
            'added_arrival_stations':len(stations),'added_arrival_triggers':len(spec['arrival_triggers'])}


def build_events(read, replacements, sources_used, spec):
    name = spec['resource']
    data,sources_used[name] = read(name)
    library,sources_used[spec['library']] = read(spec['library'])
    patched = world_tuning.patch_events(data,library,spec)
    # Only TimeScale and the update groups may differ from the baseline.
    old,new = BinaryObject(data).root,BinaryObject(patched).root
    for root in (old,new):
        root.children = [c for c in root.children if c.name not in (crc('TimeScale'),crc('UpdateGroups'))]
    if old != new:
        raise ValueError('An unrelated striking-event manager field changed')
    replacements[name] = patched
    return {'time_scale':{k:v[1] for k,v in spec['time_scale'].items()},
            'groups':{k:v['events'] for k,v in spec['groups'].items()}}


def build_density(read, replacements, sources_used, spec):
    name = spec['resource']
    data,sources_used[name] = read(name)
    patched = world_tuning.patch_density(data,spec)
    changed = world_tuning.changed_fields(BinaryObject(data).root,BinaryObject(patched).root)
    if len(changed) != len(spec['records'])*len(spec['fields']) or any(k is None for _,k in changed):
        raise ValueError(f'Unexpected changes in {name}')
    replacements[name] = patched
    return {'records':{k:v[1] for k,v in spec['records'].items()}}


def build_system_keys(read, replacements, sources_used, spec):
    name = spec['resource']
    data,sources_used[name] = read(name)
    items,sources_used[spec['items']] = read(spec['items'])
    patched = world_tuning.patch_system_keys(data,items,spec)
    # Only the listed shops may change, each by one appended inventory item.
    old = BinaryObject(data).root
    new = BinaryObject(patched).root
    if len(old.children) != len(new.children):
        raise ValueError(f'Unexpected changes in {name}')
    shops = set(spec['records'])
    for a,b in zip(old.children,new.children):
        if world_tuning.text(a,'text_hidName') in shops:
            items_b = b.child('InventoryItems').children
            del items_b[-2]
        if a != b:
            raise ValueError(f'Unexpected changes in {name}')
    replacements[name] = patched
    # The item is locked in shops until Bad Blood's Militia1 perk is earned.
    access,sources_used[spec['access']] = read(spec['access'])
    unlocked = world_tuning.unlock_system_key(items,access,spec)
    changed = world_tuning.changed_fields(BinaryObject(items).root,BinaryObject(unlocked).root)
    if [k for _,k in changed] != [crc('accessidAccessIdToLockItemInShop')]:
        raise ValueError(f'Unexpected changes in {spec["items"]}')
    replacements[spec['items']] = unlocked
    return {'item':spec['item'],'shops':spec['records'],'removed_shop_lock':spec['shop_lock']}


def build_ragdoll(read, replacements, sources_used, spec):
    name = spec['resource']
    data,sources_used[name] = read(name)
    patched = world_tuning.patch_ragdoll(data,spec)
    changed = world_tuning.changed_fields(BinaryObject(data).root,BinaryObject(patched).root)
    if len(changed) != len(spec['knots']) or any(k != crc('Value') for _,k in changed):
        raise ValueError(f'Unexpected changes in {name}')
    replacements[name] = patched
    return {'record':spec['record'],'knots':{k:v[1] for k,v in spec['knots'].items()}}


def build_stealth_walk(read, replacements, sources_used, spec):
    name = spec['resource']
    data,sources_used[name] = read(name)
    patched = world_tuning.patch_stealth_walk(data,spec)
    # Only one 4-byte hash per move may differ.
    changed = [i for i,(a,b) in enumerate(zip(data,patched)) if a != b]
    runs = [i for i in changed if i-1 not in changed]
    if len(data) != len(patched) or len(runs) != len(spec['moves']) or len(changed) > 4*len(runs)             or any(changed[j]-changed[j-1] > 3 and changed[j] not in runs for j in range(1,len(changed))):
        raise ValueError(f'Unexpected changes in {name}')
    replacements[name] = patched
    return {'moves':spec['moves']}


def build_phone_zoom(read, replacements, sources_used, spec):
    name, source = spec['resource'], spec['source']
    stock,sources_used[name] = read(name)
    video,sources_used[source] = read(source)
    if f'{zlib.crc32(stock):08X}' != spec['crc'][0]:
        raise ValueError(f'{name} is not stock; restore the original patch1 files')
    if f'{zlib.crc32(video):08X}' != spec['crc'][1]:
        raise ValueError(f'Unexpected {source}')
    replacements[name] = video
    return {'replaced_with':source}


def build_puddle_ripples(read, replacements, sources_used, spec):
    for name in spec['resources']:
        data,sources_used[name] = read(name)
        data = bytearray(data)
        if len(data) != spec['size']:
            raise ValueError(f'Unexpected puddle material layout in {name}')
        for patch in spec['patches']:
            at = patch['offset']
            if struct.unpack_from('<I',data,at-4)[0] != int(patch['param'],16):
                raise ValueError(f'Unexpected puddle material layout in {name}')
            if struct.unpack_from('<I',data,at)[0] != patch['stock']:
                raise ValueError(f'{name} is not stock; restore the original patch1 files')
            struct.pack_into('<I',data,at,patch['patched'])
        replacements[name] = bytes(data)
    return {'materials':spec['resources']}


def build_bedbug_floor(read, replacements, sources_used, spec):
    name = spec['resource']
    stock,sources_used[name] = read(name)
    if f'{zlib.crc32(stock):08X}' != spec['crc'][0]:
        raise ValueError(f'{name} is not stock; restore the original patch1 files')
    script = lua_bytecode.load(stock)
    handler = lua_bytecode.export_function(script,spec['function'].encode())
    lua_bytecode.add_entity_call(handler,b'SetEntityPosition',spec['entity'].encode(),spec['position'])
    patched = lua_bytecode.save(script)
    if f'{zlib.crc32(patched):08X}' != spec['crc'][1]:
        raise ValueError(f'Unexpected result patching {name}')
    replacements[name] = patched
    return {'function':spec['function']}


def build_takedown_dof(read, replacements, sources_used, spec):
    name = spec['resource']
    data,sources_used[name] = read(name)
    obj = BinaryObject(data)
    records = world_tuning.by_name(obj.root.children,'text_hidName',name)
    for record,paths in spec['records'].items():
        if record not in records:
            raise ValueError(f'Missing camera framing {record}')
        for path,fields in paths.items():
            node = records[record]
            for part in path.split('/'):
                node = node.child(part)
            for field,(stock,patched) in fields.items():
                key = crc(field)
                if key not in node.fields:
                    raise ValueError(f'Missing {field} in camera framing {record}')
                if node.fields[key] != bytes.fromhex(stock):
                    raise ValueError(f'Camera framing {record} is not stock; restore the original patch1 files')
                node.fields[key] = bytes.fromhex(patched)
    replacements[name] = obj.serialize()
    return {'records':len(spec['records'])}


def build(data_dir, output, features=FEATURES, base_patch1=None):
    data_dir, output = Path(data_dir).resolve(), Path(output).resolve()
    if output == data_dir or data_dir in output.parents:
        raise ValueError('Build output must be outside the game data directory')
    features = list(dict.fromkeys(features))
    unknown = set(features)-set(FEATURES)
    if not features or unknown:
        raise ValueError(f'Choose features from: {", ".join(FEATURES)}')
    sources = [Archive(Path(base_patch1).resolve() if base_patch1 else data_dir/'patch1.fat')]
    sources += [Archive(data_dir/p) for p in ['patch.fat','common.fat','worlds/windy_city/windy_city.fat','videos.fat']]
    def read(name):
        for source in sources:
            data = source.read(name)
            if data is not None:
                return data, str(source.path)
        raise ValueError(f'Missing baseline resource: {name}')

    tuning = world_tuning.load_spec()
    replacements, sources_used, details = {}, {}, {}
    if 'towers' in features:
        details['towers'] = build_towers(read,replacements,sources_used)
    if 'events' in features:
        details['events'] = build_events(read,replacements,sources_used,tuning['events'])
    for feature in world_tuning.DENSITY_FEATURES:
        if feature in features:
            details[feature] = build_density(read,replacements,sources_used,tuning['density'][feature])
    if 'system-keys' in features:
        details['system-keys'] = build_system_keys(read,replacements,sources_used,tuning['system_keys'])
    if 'ragdoll' in features:
        details['ragdoll'] = build_ragdoll(read,replacements,sources_used,tuning['ragdoll'])
    if 'stealth-walk' in features:
        details['stealth-walk'] = build_stealth_walk(read,replacements,sources_used,tuning['stealth_walk'])
    if 'phone-zoom' in features:
        details['phone-zoom'] = build_phone_zoom(read,replacements,sources_used,tuning['phone_zoom'])
    if 'puddle-ripples' in features:
        details['puddle-ripples'] = build_puddle_ripples(read,replacements,sources_used,tuning['puddle_ripples'])
    if 'takedown-dof' in features:
        details['takedown-dof'] = build_takedown_dof(read,replacements,sources_used,tuning['takedown_dof'])
    if 'bedbug-floor' in features:
        details['bedbug-floor'] = build_bedbug_floor(read,replacements,sources_used,tuning['bedbug_floor'])

    output.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='tonkapatch-data-',dir=output) as temp:
        target = Path(temp)/'patch1.fat'
        sources[0].write_overlay(target,replacements)
        manifest = {
            'version':3, 'features':features, 'details':details,
            'baseline_patch1_sha256':hashlib.sha256(sources[0].path.read_bytes()).hexdigest(),
            'baseline_patch1_dat_sha256':hashlib.sha256(sources[0].path.with_suffix('.dat').read_bytes()).hexdigest(),
            'sources':sources_used,
            'preserved_archive_entries':len(sources[0].entries.keys()-{path_hash(p) for p in replacements}),
            'changed_resources':list(replacements),
            'sha256':{name:hashlib.sha256((Path(temp)/name).read_bytes()).hexdigest() for name in ['patch1.fat','patch1.dat']},
        }
        for name in ['patch1.dat','patch1.fat']:
            shutil.copyfile(Path(temp)/name,output/name)
    (output/'tower-fast-travel-build.json').unlink(missing_ok=True)
    (output/'tonkapatch-data-build.json').write_text(json.dumps(manifest,indent=2)+'\n')
    print(f'Built {output}: {", ".join(features)}.')
    print(f'{len(replacements)} resources changed; every other patch1 entry verified unchanged.')
    print('Not installed.')
    return manifest


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--data-dir',required=True,type=Path,help='Game data_win64 directory (read-only)')
    parser.add_argument('--output',required=True,type=Path,help='Separate build output directory')
    parser.add_argument('--features',default=','.join(FEATURES),
                        help=f'Comma-separated subset of: {",".join(FEATURES)} (default: all)')
    parser.add_argument('--base-patch1',type=Path,help='Original backed-up patch1.fat when rebuilding over an installed build')
    args = parser.parse_args()
    try:
        build(args.data_dir,args.output,[f.strip() for f in args.features.split(',') if f.strip()],args.base_patch1)
    except (ValueError,OSError) as error:
        parser.exit(1,f'Error: {error}\n')
