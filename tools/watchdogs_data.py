"""Small WD1 FAT8 and binary-object reader/writer for selective data builds.

Format reference: gibbed/Gibbed.Disrupt and Fireboyd78/DisruptEd.
Keeps property payloads opaque; never converts guessed XML data types.
"""
from dataclasses import dataclass, field
from pathlib import Path
import copy
import struct
import subprocess
import tempfile
import zlib


def crc(text):
    return zlib.crc32(text.encode('utf-8'))


def path_hash(text):
    value = 0xcbf29ce484222325
    for char in text.lower().replace('/', '\\'):
        value = ((value * 0x100000001b3) ^ ord(char)) & 0xffffffffffffffff
    value &= 0xffffffff
    return value & ~0x10000 if value >> 16 == 0xffff else value


@dataclass
class Node:
    name: int
    fields: dict = field(default_factory=dict)
    children: list = field(default_factory=list)

    def child(self, name):
        matches = [c for c in self.children if c.name == crc(name)]
        if len(matches) != 1:
            raise ValueError(f'Expected one {name}, found {len(matches)}')
        return matches[0]

    def json(self):
        return {'name': f'{self.name:08X}',
                'fields': {f'{k:08X}':v.hex() for k,v in self.fields.items()},
                'children': [c.json() for c in self.children]}

    @classmethod
    def from_json(cls, value):
        return cls(int(value['name'],16),
                   {int(k,16):bytes.fromhex(v) for k,v in value['fields'].items()},
                   [cls.from_json(c) for c in value['children']])


class BinaryObject:
    def __init__(self, data):
        self.prefix = data[:16] if data[:4] == b'ESAB' else b''
        self.data = data[len(self.prefix):]
        if self.prefix:
            size, = struct.unpack_from('<I',self.prefix,4)
            if len(self.data)-size not in range(4) or any(self.data[size:]):
                raise ValueError('Invalid WLU payload size/padding')
            self.data = self.data[:size]
        if self.data[:4] != b'nbCF':
            raise ValueError('Not a supported binary object')
        self.format, self.flags = struct.unpack_from('<HH',self.data,4)
        if self.format not in (3,0x4005):
            raise ValueError(f'Unsupported binary object format {self.format:#x}')
        self.pos = 16
        self.refs = []
        self.offsets = {}
        self.root = self.node()
        if self.pos != len(self.data) and not (self.prefix and len(self.data)-self.pos < 4 and not any(self.data[self.pos:])):
            raise ValueError(f'Unconsumed binary object bytes: {len(self.data)-self.pos}')

    def take(self, size):
        value = self.data[self.pos:self.pos+size]
        if len(value) != size:
            raise ValueError('Truncated binary object')
        self.pos += size
        return value

    def u32(self):
        return struct.unpack('<I',self.take(4))[0]

    def descriptor(self):
        code = self.take(1)[0]
        if code < 254:
            return code, False
        size = 3 if self.format == 0x4005 else 4
        return int.from_bytes(self.take(size),'little'), code == 254

    def value(self):
        pos = self.pos
        size, ref = self.descriptor()
        if not ref:
            return self.take(size)
        saved = self.pos
        self.pos = pos-size
        if self.pos < 16:
            raise ValueError('Invalid property reference')
        result = self.value()
        self.pos = saved
        return result

    def node(self):
        start = self.pos
        count, ref = self.descriptor()
        if ref:
            # A copy, as in the plugin: editing one use must not change the others.
            return copy.deepcopy(self.offsets[start-count] if self.format == 0x4005 else self.refs[count])
        result = Node(self.u32())
        self.refs.append(result)
        self.offsets[start] = result
        if self.format == 3:
            fields, ref = self.descriptor()
            if ref:
                raise ValueError('Unexpected v3 property-list reference')
            for _ in range(fields):
                key = self.u32()
                result.fields[key] = self.value()
        else:
            size = int.from_bytes(self.take(2),'little')
            start = self.pos
            end = start+size
            fields, ref = self.descriptor()
            saved = self.pos
            if ref:
                self.pos = start-fields
                fields, ref = self.descriptor()
                if ref:
                    raise ValueError('Nested property-list reference')
            keys = [self.u32() for _ in range(fields)]
            if self.data[start] == 254:
                self.pos = saved
            for key in keys:
                result.fields[key] = self.value()
            if self.pos != end:
                raise ValueError('Property-block length mismatch')
        result.children = [self.node() for _ in range(count)]
        return result

    def serialize(self):
        wide = 3 if self.format == 0x4005 else 4
        def descriptor(value):
            return bytes([value]) if value < 254 else b'\xff'+value.to_bytes(wide,'little')
        objects = 0
        values = 0
        def emit(node):
            nonlocal objects, values
            objects += 1
            values += len(node.fields)
            out = descriptor(len(node.children))+struct.pack('<I',node.name)
            if self.format == 3:
                out += descriptor(len(node.fields))
                for key,value in node.fields.items():
                    out += struct.pack('<I',key)+descriptor(len(value))+value
            else:
                attrs = descriptor(len(node.fields))
                attrs += b''.join(struct.pack('<I',k) for k in node.fields)
                attrs += b''.join(descriptor(len(v))+v for v in node.fields.values())
                if len(attrs) > 32767:
                    raise ValueError('Property block exceeds signed 16-bit size')
                out += struct.pack('<H',len(attrs))+attrs
            return out+b''.join(emit(c) for c in node.children)
        body = emit(self.root)
        # v3 header: object references and field count. v5: object count plus
        # root property count, then child-object count (DisruptEd convention).
        counts = (objects-1,values) if self.format == 3 else (objects-1+max(1,len(self.root.fields)),objects-1)
        out = b'nbCF'+struct.pack('<HHII',self.format,self.flags,*counts)+body
        if self.prefix:
            prefix = bytearray(self.prefix)
            struct.pack_into('<I',prefix,4,len(out))
            out = bytes(prefix)+out
            out += b'\0'*((-len(out))%4)
        # Check every opaque value and child order before delivering bytes.
        if BinaryObject(out).root != self.root:
            raise ValueError('Binary-object round trip changed the tree')
        return out


@dataclass
class Entry:
    offset: int
    size: int
    usize: int
    scheme: int


class Archive:
    def __init__(self, path):
        self.path = Path(path)
        data = self.path.read_bytes()
        magic, version, self.flags, count = struct.unpack_from('<4I',data)
        if (magic,version,self.flags) != (0x46415433,8,0x320504):
            raise ValueError('Expected a Watch_Dogs PC FAT8 archive')
        self.entries = {}
        for key,b,c,d in struct.iter_unpack('<4I',data[16:16+count*16]):
            if key in self.entries:
                raise ValueError('Duplicate archive path hash')
            self.entries[key] = Entry(d<<3|c>>29,c&0x1fffffff,b>>3,b&7)
        self.trailer = data[16+count*16:]
        if self.trailer != b'\0'*4:
            raise ValueError('Unsupported FAT localization trailer')

    def packed(self, key):
        entry = self.entries[key]
        with self.path.with_suffix('.dat').open('rb') as stream:
            stream.seek(entry.offset)
            data = stream.read(entry.size)
        if len(data) != entry.size:
            raise ValueError('Truncated DAT entry')
        return data

    def read(self, name):
        key = path_hash(name)
        if key not in self.entries:
            return None
        entry = self.entries[key]
        data = self.packed(key)
        if entry.scheme == 0:
            return data
        if entry.scheme != 3:
            raise ValueError(f'Unsupported compression scheme {entry.scheme}')
        return decode_xmem(data,entry.usize)

    def write_overlay(self, output, replacements):
        """Preserve every other entry's compressed bytes; never edits the input."""
        output = Path(output).resolve()
        if output in (self.path.resolve(),self.path.with_suffix('.dat').resolve()):
            raise ValueError('Output must not overwrite the input archive')
        output.parent.mkdir(parents=True,exist_ok=True)
        replacements = {path_hash(k):v for k,v in replacements.items()}
        entries = []
        with output.with_suffix('.dat').open('wb') as stream:
            for key in sorted(self.entries.keys()|replacements.keys()):
                stream.write(b'\0'*((-stream.tell())%16))
                offset = stream.tell()
                if key in replacements:
                    data = replacements[key]
                    usize,scheme = 0,0
                else:
                    old = self.entries[key]
                    data = self.packed(key)
                    usize,scheme = old.usize,old.scheme
                stream.write(data)
                entries.append(struct.pack('<4I',key,usize<<3|scheme,
                                           len(data)|((offset&7)<<29),offset>>3))
        output.with_suffix('.fat').write_bytes(struct.pack('<4I',0x46415433,8,self.flags,len(entries))+b''.join(entries)+self.trailer)
        result = Archive(output.with_suffix('.fat'))
        for key in self.entries.keys()-replacements.keys():
            if result.packed(key) != self.packed(key):
                raise ValueError('An unrelated archive entry changed')
        for key,value in replacements.items():
            if result.packed(key) != value:
                raise ValueError('Replacement verification failed')


def decode_xmem(data,expected):
    header = struct.unpack_from('>6I2Q2I',data)
    magic,version,z1,z2,window,chunk,total,_,maxout,maxin = header
    if (magic,version,z1,z2,window,total) != (0x0ff512ee,0x01030000,0,0,32768,expected):
        raise ValueError('Unsupported XMem stream')
    output = bytearray()
    pos = 48
    with tempfile.TemporaryDirectory(prefix='TonkaPatch-XMem-') as directory:
        temp = Path(directory)
        while len(output) < total:
            size, = struct.unpack_from('>I',data,pos)
            pos += 4
            stream = data[pos:pos+size]
            pos += size
            cursor,produced,count = 0,0,0
            blocks = bytearray()
            goal = min(maxout,total-len(output))
            while produced < goal:
                if stream[cursor] == 255:
                    outsize,insize = struct.unpack_from('>HH',stream,cursor+1)
                    cursor += 5
                else:
                    insize, = struct.unpack_from('>H',stream,cursor)
                    outsize = 32768
                    cursor += 2
                blocks += struct.pack('<IHH',0,insize,outsize)+stream[cursor:cursor+insize]
                cursor += insize
                produced += outsize
                count += 1
            if produced != goal or any(stream[cursor:]):
                raise ValueError('Malformed XMem chunk')
            cab = struct.pack('<4s5IBB5H',b'MSCF',0,62+len(blocks),0,44,0,3,1,1,1,0,0,0)
            cab += struct.pack('<IHH',62,count,0x0f03)
            cab += struct.pack('<IIHHHH',goal,0,0,0,0,0)+b'c\0'+blocks
            (temp/'chunk.cab').write_bytes(cab)
            (temp/'c').unlink(missing_ok=True)
            result = subprocess.run(['expand.exe','-F:*',str(temp/'chunk.cab'),str(temp/'c')],capture_output=True,timeout=30)
            if result.returncode or not (temp/'c').exists():
                raise ValueError('Windows expand.exe could not decode XMem chunk')
            decoded = (temp/'c').read_bytes()
            if len(decoded) != goal:
                raise ValueError('XMem decoded size mismatch')
            output += decoded
    if pos != len(data):
        raise ValueError('Unconsumed XMem data')
    return bytes(output)
