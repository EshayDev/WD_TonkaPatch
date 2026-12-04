"""Build the optional tower-fast-travel patch1 pair; never installs it."""
import argparse
import copy
import hashlib
import json
import math
from pathlib import Path
import shutil
import struct
import tempfile

from watchdogs_data import Archive, BinaryObject, Node, crc, path_hash

ROOT = Path(__file__).resolve().parents[1]
WORLD = 'worlds/windy_city/generated/wlu/wlu_data_world.xml.data.fcb'
ICONS = 'generated/databases/generic/mapicondescription.lib'
STATIC = 'worlds/windy_city/generated/objectstaticdata.obj'


def build(data_dir, output, base_patch1=None):
    data_dir, output = Path(data_dir).resolve(), Path(output).resolve()
    if output == data_dir or data_dir in output.parents:
        raise ValueError('Build output must be outside the game data directory')
    spec = json.loads((ROOT/'data/tower_fast_travel.json').read_text())
    sources = [Archive(Path(base_patch1).resolve() if base_patch1 else data_dir/'patch1.fat')]
    sources += [Archive(data_dir/p) for p in ['patch.fat','common.fat','worlds/windy_city/windy_city.fat']]
    def read(name):
        for source in sources:
            data = source.read(name)
            if data is not None:
                return data, str(source.path)
        raise ValueError(f'Missing baseline resource: {name}')

    world,world_source = read(WORLD)
    icons,icons_source = read(ICONS)
    static,static_source = read(STATIC)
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
    replacements = {WORLD:w.serialize(),ICONS:db.serialize(),STATIC:metadata.serialize()}
    checked = BinaryObject(replacements[WORLD]).root
    del checked.child('Entities').children[-len(additions):]
    if checked != old_world:
        raise ValueError('An existing world node changed')
    checked = BinaryObject(replacements[ICONS]).root
    del checked.children[-len(records):]
    if checked != old_db:
        raise ValueError('An existing map-icon record changed')
    checked = BinaryObject(replacements[STATIC]).root
    del checked.children[-len(stations):]
    if checked != old_metadata:
        raise ValueError('An existing static metadata record changed')

    output.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='tower-build-',dir=output) as temp:
        target = Path(temp)/'patch1.fat'
        sources[0].write_overlay(target,replacements)
        manifest = {
            'feature':'Tower Fast Travel', 'version':2,
            'baseline_patch1_sha256':hashlib.sha256(sources[0].path.read_bytes()).hexdigest(),
            'baseline_patch1_dat_sha256':hashlib.sha256(sources[0].path.with_suffix('.dat').read_bytes()).hexdigest(),
            'sources':{WORLD:world_source,ICONS:icons_source,STATIC:static_source},
            'added_entities':len(additions),'added_map_records':len(records),
            'added_arrival_stations':len(stations),'added_arrival_triggers':len(spec['arrival_triggers']),
            'preserved_archive_entries':len(sources[0].entries.keys()-{path_hash(p) for p in replacements}),
            'changed_resources':list(replacements),
            'sha256':{name:hashlib.sha256((Path(temp)/name).read_bytes()).hexdigest() for name in ['patch1.fat','patch1.dat']},
        }
        for name in ['patch1.dat','patch1.fat']:
            shutil.copyfile(Path(temp)/name,output/name)
    (output/'tower-fast-travel-build.json').write_text(json.dumps(manifest,indent=2)+'\n')
    print(f'Built {output}: 15 destinations, one locked Rossi icon, one data sentinel.')
    print('Only world/map-icon/static-metadata resources changed; existing patch1 entries verified unchanged.')
    print('Not installed. Use with [Tower Fast Travel] Enabled=true in WD_TonkaPatch.ini.')
    return manifest


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--data-dir',required=True,type=Path,help='Game data_win64 directory (read-only)')
    parser.add_argument('--output',required=True,type=Path,help='Separate build output directory')
    parser.add_argument('--base-patch1',type=Path,help='Original backed-up patch1.fat when rebuilding an installed test')
    args = parser.parse_args()
    try:
        build(args.data_dir,args.output,args.base_patch1)
    except (ValueError,OSError) as error:
        parser.exit(1,f'Error: {error}\n')
