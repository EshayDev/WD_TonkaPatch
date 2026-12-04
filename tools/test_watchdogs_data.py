"""Archive-preservation, binary-reference and tower-data consistency checks."""
import json
import math
from pathlib import Path
import re
import struct
import tempfile
import unittest

from watchdogs_data import Archive, BinaryObject, Node, crc, path_hash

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
        self.assertIs(obj.root.children[0],obj.root.children[1])
        self.assertEqual(obj.root.children[0].fields,{crc('a'):b'hello\0',crc('b'):b'hello\0'})
        self.assertEqual(BinaryObject(obj.serialize()).root,obj.root)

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
            # Rossi deliberately lands ~2 m away from the map marker.
            self.assertLess(math.dist(position,struct.unpack('<3f',station.fields[crc('hidPosition')])),3.0)
            self.assertEqual(station.fields[crc('selFastTravelStationType')],b'\x02')
            self.assertEqual(trigger.fields[crc('hidPos')],marker.fields[crc('hidPos')])
            self.assertNotIn(crc('CDominoComponent'),[n.name for n in trigger.child('Components').children])
            self.assertGreater(len(trigger.child('Components').child('CEventComponent').child('hidLinks').children),0)


if __name__ == '__main__':
    unittest.main()
