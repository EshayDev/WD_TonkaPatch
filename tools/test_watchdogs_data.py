"""Archive-preservation, binary-reference and tower-data consistency checks."""
import json
import math
from pathlib import Path
import re
import struct
import tempfile
import unittest

from watchdogs_data import Archive, BinaryObject, Node, crc, path_hash
import tower_arrivals
import world_tuning

ROOT = Path(__file__).resolve().parents[1]


class DataTests(unittest.TestCase):
    def test_v3_shared_objects_and_values(self):
        # Independently encoded v3 fixture: root, two references to one child;
        # child property two uses a backwards reference to property's one data.
        header = b'nbCF'+struct.pack('<HHII',3,0,2,2)
        data = bytearray(header+b'\x02'+struct.pack('<I',crc('root'))+b'\x00')
        data += b'\x00'+struct.pack('<I',crc('child'))+b'\x02'
        data += struct.pack('<I',crc('a'))
        start = len(data)
        data += b'\x06hello\0'+struct.pack('<I',crc('b'))
        data += b'\xfe'+struct.pack('<I',len(data)-start)
        data += b'\xfe'+struct.pack('<I',1)
        obj = BinaryObject(bytes(data))
        self.assertEqual(obj.root.children[0],obj.root.children[1])
        self.assertEqual(obj.root.children[0].fields,{crc('a'):b'hello\0',crc('b'):b'hello\0'})
        self.assertEqual(BinaryObject(obj.serialize()).root,obj.root)
        # A reference is a copy, as in the plugin: editing one use leaves the other.
        obj.root.children[1].fields[crc('a')] = b'other\0'
        self.assertEqual(obj.root.children[0].fields[crc('a')],b'hello\0')

    def test_v5_shared_hash_list_and_value(self):
        header = b'nbCF'+struct.pack('<HHII',0x4005,0,3,2)
        data = bytearray(header+b'\x02'+struct.pack('<I',crc('root'))+b'\x01\0\0')
        data += b'\x00'+struct.pack('<I',crc('child'))+struct.pack('<H',12)
        hashes = len(data)
        data += b'\x01'+struct.pack('<I',crc('a'))
        value = len(data)
        data += b'\x06hello\0'
        data += b'\x00'+struct.pack('<I',crc('child'))+struct.pack('<H',8)
        data += b'\xfe'+(len(data)-hashes).to_bytes(3,'little')
        data += b'\xfe'+(len(data)-value).to_bytes(3,'little')
        obj = BinaryObject(bytes(data))
        self.assertEqual(obj.root.children[0],obj.root.children[1])
        self.assertEqual(BinaryObject(obj.serialize()).root,obj.root)

    def test_overlay_preserves_unknown_compressed_entries(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            # Scheme 2 is deliberately opaque to this reader; copying it must
            # preserve the compressed bytes and metadata without decoding it.
            packed = b'opaque compressed payload\x00\xff'
            old = b'original uncompressed value'
            keys = [path_hash('unknown'),path_hash('replace')]
            entries = [struct.pack('<4I',keys[0],1234<<3|2,len(packed),0),
                       struct.pack('<4I',keys[1],0,len(old)|((len(packed)&7)<<29),len(packed)>>3)]
            (root/'base.fat').write_bytes(struct.pack('<4I',0x46415433,8,0x320504,2)+b''.join(entries)+b'\0'*4)
            (root/'base.dat').write_bytes(packed+old)
            source = Archive(root/'base.fat')
            source.write_overlay(root/'output.fat',{'replace':b'new','added':b'addition'})
            output = Archive(root/'output.fat')
            self.assertEqual(output.packed(keys[0]),packed)
            self.assertEqual(output.entries[keys[0]].scheme,2)
            self.assertEqual(output.entries[keys[0]].usize,1234)
            self.assertEqual(output.read('replace'),b'new')
            self.assertEqual(output.read('added'),b'addition')
            self.assertEqual(source.read('replace'),old)
            with self.assertRaises(ValueError):
                source.write_overlay(root/'base.fat',{})

    def test_tower_manifest_and_native_ids_agree(self):
        spec = json.loads((ROOT/'data/tower_fast_travel.json').read_text())
        header = (ROOT/'src/hooks/tower_fast_travel_data.hpp').read_text()
        actual = re.findall(r'\{(\d+)ULL,\s*(\d+),\s*"(Items\.\d+)"\}',header)
        expected = [(str(t['entity']),str(t['localization']),t['item']) for t in spec['towers']]
        self.assertEqual(actual,expected)
        self.assertEqual(len(set(t['item'] for t in spec['towers'])),15)
        self.assertEqual(spec['towers'][10]['item'],'Items.2980737819')
        self.assertIn(str(spec['sentinel'])+'ULL',header)
        self.assertIn(str(spec['locked_marker'])+'ULL',header)
        nodes = [Node.from_json(n) for n in spec['entities']]
        self.assertEqual(len({n.fields[crc('disEntityId')] for n in nodes}),17)
        for node in nodes:
            components = node.child('Components')
            self.assertNotIn(crc('CDominoComponent'),[c.name for c in components.children])
            self.assertNotIn(crc('ArchetypeGuid'),node.fields)
        records = [Node.from_json(n) for n in spec['records']]
        self.assertEqual([r.fields[crc('selFastTravelDisplayOption')] for r in records],[b'\x03',b'\0'])
        self.assertTrue(all(r.fields[crc('bDisabledInTbonesDlc')]==b'\x01' for r in records))

    def test_every_marker_resolves_to_its_own_arrival_station(self):
        # The actual native travel path selects the closest CStationMetadata,
        # not the marker itself. Missing this table sent the first build to trains.
        spec = json.loads((ROOT/'data/tower_fast_travel.json').read_text())
        stations = [Node.from_json(n) for n in spec['stations']]
        triggers = [Node.from_json(n) for n in spec['arrival_triggers']]
        # Do not depend on manifest entity order for the marker lookup.
        markers = {int.from_bytes(n.fields[crc('disEntityId')],'little'):n
                   for n in [Node.from_json(n) for n in spec['entities']]}
        self.assertEqual(len(stations),15)
        self.assertEqual(len(triggers),15)
        for tower,station,trigger in zip(spec['towers'],stations,triggers):
            marker = markers[tower['entity']]
            position = struct.unpack('<3f',marker.fields[crc('hidPos')])
            closest = min(stations,key=lambda n:math.dist(position,struct.unpack('<3f',n.fields[crc('hidPosition')])))
            self.assertIs(closest,station)
            # Arrivals are on the street, where the game's death respawn would
            # put a player who fell from the control box (tower_arrivals.py).
            arrival = struct.unpack('<3f',station.fields[crc('hidPosition')])
            self.assertGreaterEqual(math.dist(position[:2],arrival[:2]),tower_arrivals.MIN_DISTANCE-0.01)
            self.assertLess(math.dist(position[:2],arrival[:2]),200.0)
            self.assertEqual(station.fields[crc('selFastTravelStationType')],b'\x02')
            self.assertEqual(trigger.fields[crc('hidPos')],marker.fields[crc('hidPos')])
            self.assertNotIn(crc('CDominoComponent'),[n.name for n in trigger.child('Components').children])
            self.assertGreater(len(trigger.child('Components').child('CEventComponent').child('hidLinks').children),0)


def record(name, **floats):
    fields = {crc('text_hidName'):name.encode()+b'\0',crc('hidKey'):struct.pack('<I',crc(name))}
    fields.update({crc(k):struct.pack('<f',v) for k,v in floats.items()})
    return Node(0x72DE4948,fields)


def binary(root):
    obj = BinaryObject.__new__(BinaryObject)
    obj.prefix,obj.format,obj.flags,obj.root = b'',3,0,root
    return obj.serialize()


class WorldTuningTests(unittest.TestCase):
    def setUp(self):
        self.spec = world_tuning.load_spec()

    def test_density_spec_only_reduces_spacing(self):
        for feature in world_tuning.DENSITY_FEATURES:
            for name,(stock,patched) in self.spec['density'][feature]['records'].items():
                self.assertLessEqual(stock[0],stock[1],name)
                self.assertLessEqual(patched[0],patched[1],name)
                self.assertTrue(all(0 < p < s for s,p in zip(stock,patched)),name)

    def test_density_patch_checks_stock_and_preserves_other_records(self):
        spec = self.spec['density']['civilians']
        records = [record(n,fDistanceMin=s[0],fDistanceMax=s[1]) for n,(s,_) in spec['records'].items()]
        records.append(record('Specific.BrandWeek',fDistanceMin=2,fDistanceMax=4))
        data = binary(Node(crc('lib'),{},records))
        patched = BinaryObject(world_tuning.patch_density(data,spec)).root
        values = {world_tuning.text(n,'text_hidName'):n for n in patched.children}
        for name,(_,(low,high)) in spec['records'].items():
            self.assertEqual(values[name].fields[crc('fDistanceMin')],struct.pack('<f',low))
            self.assertEqual(values[name].fields[crc('fDistanceMax')],struct.pack('<f',high))
        self.assertEqual(values['Specific.BrandWeek'],records[-1])
        with self.assertRaises(ValueError):
            world_tuning.patch_density(world_tuning.patch_density(data,spec),spec)

    def test_event_patch_uses_library_keys_and_keeps_sentinel(self):
        spec = self.spec['events']
        names = sorted({e for g in spec['groups'].values() for e in g['stock']+g['events']})
        library = binary(Node(crc('lib'),{},[record(n) for n in names]))
        def group(name,events,cooldown):
            items = [Node(world_tuning.EVENT,{world_tuning.EVENT:struct.pack('<I',crc(e))}) for e in events]
            items.append(Node(world_tuning.EVENT,{world_tuning.EVENT:b'\xff'}))
            return Node(crc('UpdateGroup'),{crc('text_sGroupName'):name.encode()+b'\0'},
                        [Node(crc('StrikingEventsList'),{},items),
                         Node(crc('CoolDown'),{crc('fSpawnedCooldownMin'):struct.pack('<f',cooldown)})])
        scale = Node(crc('TimeScale'),{crc(k):struct.pack('<f',v[0]) for k,v in spec['time_scale'].items()})
        groups = [group(n,g['stock'],i) for i,(n,g) in enumerate(spec['groups'].items())]
        data = binary(Node(crc('obj'),{},[scale,Node(crc('UpdateGroups'),{},groups)]))
        patched = BinaryObject(world_tuning.patch_events(data,library,spec)).root
        result = world_tuning.by_name(patched.child('UpdateGroups').children,'text_sGroupName','test')
        for name,edit in spec['groups'].items():
            expected = [struct.pack('<I',crc(e)) for e in edit['events']]+[b'\xff']
            self.assertEqual(world_tuning.event_list(result[name]),expected)
        stock = {n:i for i,n in enumerate(spec['groups'])}
        self.assertEqual(result['Services'].child('CoolDown').fields[crc('fSpawnedCooldownMin')],struct.pack('<f',stock['Crime']))
        self.assertEqual(result['Crime'].child('CoolDown').fields[crc('fSpawnedCooldownMin')],struct.pack('<f',stock['Services']))
        self.assertEqual(patched.child('TimeScale').fields[crc('fMission')],struct.pack('<f',0))
        with self.assertRaises(ValueError):
            world_tuning.patch_events(world_tuning.patch_events(data,library,spec),library,spec)

    def test_system_keys_added_once_per_shop_even_with_shared_inventory(self):
        spec = self.spec['system_keys']
        item = crc('itemsItem')
        stock = [b'\xf3\xaa\x69\xf8',b'\xff']
        shared = Node(crc('InventoryItems'),{},[Node(crc('Item'),{item:v}) for v in stock])
        shops = [Node(0x72DE4948,{crc('text_hidName'):n.encode()+b'\0'},[shared]) for n in spec['records']]
        dlc = Node(0x72DE4948,{crc('text_hidName'):b'PawnShop.dlc01_Template\0'},[shared])
        data = binary(Node(crc('lib'),{},shops+[dlc]))
        items = binary(Node(crc('lib'),{},[record(spec['item'])]))
        key = struct.pack('<I',crc(spec['item']))
        patched = BinaryObject(world_tuning.patch_system_keys(data,items,spec)).root
        for node in patched.children:
            values = [c.fields[item] for c in node.child('InventoryItems').children]
            in_spec = world_tuning.text(node,'text_hidName') in spec['records']
            self.assertEqual(values,[stock[0],key,b'\xff'] if in_spec else stock)
        with self.assertRaises(ValueError):
            world_tuning.patch_system_keys(world_tuning.patch_system_keys(data,items,spec),items,spec)

    def test_system_key_shop_lock_removed_only_for_the_militia_perk(self):
        spec = self.spec['system_keys']
        access = binary(Node(crc('lib'),{},[record(spec['shop_lock']),record('Other.Perk')]))
        def items(lock):
            shop = Node(crc('ShopProperties'),{crc('accessidAccessIdToLockItemInShop'):lock})
            node = Node(0x72DE4948,{crc('text_hidName'):spec['item'].encode()+b'\0'},
                        [Node(crc('ItemDescriptor'),{},[shop])])
            return binary(Node(crc('lib'),{},[node]))
        patched = BinaryObject(world_tuning.unlock_system_key(items(struct.pack('<I',crc(spec['shop_lock']))),access,spec)).root
        shop = patched.children[0].child('ItemDescriptor').child('ShopProperties')
        self.assertEqual(shop.fields[crc('accessidAccessIdToLockItemInShop')],b'\xff')
        for lock in (b'\xff',struct.pack('<I',crc('Other.Perk'))):
            with self.assertRaises(ValueError):
                world_tuning.unlock_system_key(items(lock),access,spec)

    def test_ragdoll_changes_only_damage_of_listed_knots(self):
        spec = self.spec['ragdoll']
        stock = [(0,0,1,0),(0.99,-0.004274759907275438,-1,0),(0.99,-0.004274759907275438,0.01,0),
                 (1,2.5,0,0),(1,2.5,12.8,0),(45,15,-0.35,0),(45,15,9.8,0),(65,60,0,0)]
        knots = [Node(crc('Knot'),{crc('Value'):struct.pack('<4f',*v)}) for v in stock]
        curve = Node(crc('curveCurve'),{},[Node(crc('Knots'),{},knots)])
        node = Node(0x72DE4948,{crc('text_hidName'):spec['record'].encode()+b'\0'},[curve])
        other = Node(0x72DE4948,{crc('text_hidName'):b'StimEffectCurves.Other\0'},[curve])
        data = binary(Node(crc('lib'),{},[node,other]))
        patched = BinaryObject(world_tuning.patch_ragdoll(data,spec)).root
        result = [struct.unpack('<4f',k.fields[crc('Value')])
                  for k in patched.children[0].child('curveCurve').child('Knots').children]
        for i,(old,new) in enumerate(zip(stock,result)):
            old = struct.unpack('<4f',struct.pack('<4f',*old))
            expected = spec['knots'].get(str(i),[None,old[1]])[1]
            self.assertAlmostEqual(new[1],expected,5)
            self.assertEqual((new[0],new[2],new[3]),(old[0],old[2],old[3]))
        self.assertEqual(patched.children[1],other)
        with self.assertRaises(ValueError):
            world_tuning.patch_ragdoll(world_tuning.patch_ragdoll(data,spec),spec)

    def test_stealth_walk_swaps_only_the_two_move_fixups(self):
        spec = self.spec['stealth_walk']
        old,new = (int(h,16) for h in spec['hash'])
        moves = [0x11111111,int(spec['moves'][0],16),0x22222222,int(spec['moves'][1],16)]
        sizes = [64]*len(moves)
        move_data = b''.join(struct.pack('<I',m)+b'\0'*60 for m in moves)
        offsets = [i*64+spec['offset'] for i in range(len(moves))]
        def u32s(values):
            return struct.pack(f'<I{len(values)}I',len(values),*values)
        values = Node(crc('PMSVALUEPARAM_VALUES'),{},[Node(crc('v'),{crc('hash'):struct.pack('<I',h)}) for h in (old,new)])
        fixups = Node(crc('PMSVALUEPARAM_FIXUPS'),{crc('offsetsArray'):u32s(offsets),crc('hashesArray'):u32s([old]*4)})
        info = Node(crc('PerMoveResourceInfo'),{crc('sizes'):u32s(sizes),crc('rootNodeIds'):u32s(moves)})
        fcb = binary(Node(crc('ROOT'),{},[values,fixups,info]))
        data = struct.pack('<3I',len(moves),len(move_data),len(fcb))+move_data+fcb
        patched = world_tuning.patch_stealth_walk(data,spec)
        _,fixup,_ = world_tuning.stealth_walk_fixups(patched,spec)
        self.assertEqual(world_tuning.array(fixup,'hashesArray'),[old,new,old,new])
        self.assertEqual(len(patched),len(data))
        with self.assertRaises(ValueError):
            world_tuning.patch_stealth_walk(patched,spec)


class TowerArrivalTests(unittest.TestCase):
    def lane(self, kind, points):
        data = struct.pack('<I',kind)+b'\0'*16+struct.pack('<I',len(points))
        length = 0.0
        for i,p in enumerate(points):
            length += math.dist(points[i-1],p) if i else 0.0
            data += struct.pack('<4f',*p,length)
        return data

    def test_sidewalk_lanes_parse_and_other_lanes_are_ignored(self):
        road = self.lane(crc('CRoadLaneTypeRoad'),[(0,0,0),(5,0,0)])
        walk = self.lane(tower_arrivals.SIDEWALK,[(0,1,2),(3,5,2),(3,9,2)])
        bogus = struct.pack('<I',tower_arrivals.SIDEWALK)+b'\0'*16+struct.pack('<I',2)+struct.pack('<8f',0,0,0,0,9,0,0,1)
        data = struct.pack('<8I',12,0,0,0,0,0,0,0)+road+walk+bogus
        self.assertEqual(tower_arrivals.sidewalks(data),[[(0,1,2),(3,5,2),(3,9,2)]])

    def test_arrival_is_closest_point_outside_the_exclusion_radius(self):
        lanes = [[(-50,5,0),(50,5,0)],[(0,30,0),(0,40,0)],[(25,0,200),(25,10,200)]]
        x,y,z = tower_arrivals.arrival((0,0,10),lanes)
        self.assertAlmostEqual(math.hypot(x,y),20.0,places=3)
        self.assertAlmostEqual(y,5.0,places=3)
        self.assertAlmostEqual(z,tower_arrivals.STANDING,places=3)
        # A lane already outside the radius uses its own closest point.
        self.assertEqual(tower_arrivals.arrival((0,0,0),[[(-5,30,1),(5,30,1)]])[:2],(0.0,30.0))


if __name__ == '__main__':
    unittest.main()
