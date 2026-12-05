"""Street-level tower arrivals, chosen the way the game picks a death respawn.

The campaign respawns the player on the closest sidewalk point that is at least
20 m (horizontally) from where they died, and within 85 m of that height
(CRespawnStrategyNearDeathSpot; sidewalk lanes from the road network). Using
the tower's control box as the "death spot" gives the street where jumping off
the tower would put you.

Regenerate the station positions in data/tower_fast_travel.json with:
    python tools/tower_arrivals.py --data-dir "...\\Watch_Dogs\\data_win64"
"""
import argparse
import json
import math
from pathlib import Path
import struct

from watchdogs_data import Archive, Node, crc

ROOT = Path(__file__).resolve().parents[1]
SPEC = ROOT/'data/tower_fast_travel.json'
ROAD_NETWORK = 'worlds/windy_city/generated/roadnetwork/roadnetwork_lowres.rnf'
SIDEWALK = crc('CRoadLaneTypeSidewalk')
MIN_DISTANCE = 20.0   # respawn service default exclusion radius around the death spot
MAX_HEIGHT = 85.0     # half of the 170 m exclusion-cylinder height
STANDING = 0.1        # place feet just above the lane surface


def sidewalks(data):
    """Return sidewalk lane polylines [(x, y, z), ...] from a road network.

    Lanes are stored as: type hash, 16 bytes, point count, then points of
    (x, y, z, distance along the lane). A lane is only accepted when its
    stored distances match its geometry, which rejects stray hash matches.
    """
    if struct.unpack_from('<I', data, 0)[0] != 12:
        raise ValueError('Unexpected road network version')
    key, lanes, offset = struct.pack('<I', SIDEWALK), [], 32
    while (offset := data.find(key, offset)) >= 0:
        if offset % 4 == 0 and offset+24 <= len(data):
            count = struct.unpack_from('<I', data, offset+20)[0]
            if 2 <= count <= 200 and offset+24+16*count <= len(data):
                points = [struct.unpack_from('<4f', data, offset+24+16*i) for i in range(count)]
                if points[0][3] == 0 and all(abs(math.dist(a[:3], b[:3])-(b[3]-a[3])) < 0.05+0.01*b[3]
                                             for a, b in zip(points, points[1:])):
                    lanes.append([p[:3] for p in points])
        offset += 4
    return lanes


def arrival(position, lanes, min_distance=MIN_DISTANCE, max_height=MAX_HEIGHT):
    """Closest sidewalk point at least min_distance away horizontally."""
    px, py, pz = position
    best = None
    for lane in lanes:
        for a, b in zip(lane, lane[1:]):
            dx, dy = b[0]-a[0], b[1]-a[1]
            fx, fy = a[0]-px, a[1]-py
            qa, qb, qc = dx*dx+dy*dy, 2*(fx*dx+fy*dy), fx*fx+fy*fy-min_distance**2
            if qa == 0:
                ts = [0.0]
            else:
                closest = min(1.0, max(0.0, -qb/(2*qa)))
                ts = [closest]
                # Inside the exclusion circle: the nearest allowed points are
                # where the segment leaves it.
                disc = qb*qb-4*qa*qc
                if disc >= 0:
                    root = math.sqrt(disc)
                    ts += [t for t in ((-qb-root)/(2*qa), (-qb+root)/(2*qa)) if 0 <= t <= 1]
                ts += [0.0, 1.0]
            for t in ts:
                q = (a[0]+t*dx, a[1]+t*dy, a[2]+t*(b[2]-a[2]))
                d = math.hypot(q[0]-px, q[1]-py)
                if d >= min_distance-1e-3 and abs(q[2]-pz) <= max_height:
                    key = (round(d, 2), abs(q[2]-pz))
                    if best is None or key < best[0]:
                        best = (key, q)
    if best is None:
        raise ValueError(f'No sidewalk near {position}')
    x, y, z = best[1]
    return (x, y, z+STANDING)


def update_spec(lanes):
    text = SPEC.read_text()
    spec = json.loads(text)
    markers = {int.from_bytes(n.fields[crc('disEntityId')], 'little'): n
               for n in map(Node.from_json, spec['entities'])}
    field = f'{crc("hidPosition"):08X}'
    results = []
    for tower, station in zip(spec['towers'], spec['stations']):
        console = struct.unpack('<3f', markers[tower['entity']].fields[crc('hidPos')])
        point = arrival(console, lanes)
        old = station['fields'][field]
        new = struct.pack('<3f', *point).hex()
        # Keyed by hidPosition, so marker and trigger hidPos values are untouched.
        entry = f'"{field}": "{old}"'
        if text.count(entry) != 1:
            raise ValueError(f'Station position {old} is not unique in the manifest')
        text = text.replace(entry, f'"{field}": "{new}"')
        name = bytes.fromhex(station['fields'][f'{crc("sNameAsString"):08X}'])[:-1].decode()
        results.append((name, console, point))
    SPEC.write_text(text)
    return results


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--data-dir', required=True, type=Path, help='Game data_win64 directory (read-only)')
    args = parser.parse_args()
    data = Archive(args.data_dir/'worlds/windy_city/windy_city.fat').read(ROAD_NETWORK)
    if data is None:
        parser.exit(1, f'Error: {ROAD_NETWORK} not found\n')
    lanes = sidewalks(data)
    print(f'{len(lanes)} sidewalk lanes')
    for name, console, point in update_spec(lanes):
        print(f'{name:18} {math.hypot(point[0]-console[0], point[1]-console[1]):6.1f} m '
              f'({point[0]:.2f}, {point[1]:.2f}, {point[2]:.2f})')
