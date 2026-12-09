"""Compiled Domino scripts: Lua 5.1 bytecode with 4-byte float numbers and
8-byte size_t. Reads and writes it byte for byte, and adds a guarded engine call
to a mission script's export handler.

The C++ port is src/gamedata/lua_bytecode.cpp.
"""
import struct

HEADER = b'\x1bLuaQ\x00\x01\x04\x08\x04\x04\x00'
OPS = ('MOVE LOADK LOADBOOL LOADNIL GETUPVAL GETGLOBAL GETTABLE SETGLOBAL SETUPVAL SETTABLE '
       'NEWTABLE SELF ADD SUB MUL DIV MOD POW UNM NOT LEN CONCAT JMP EQ LT LE TEST TESTSET '
       'CALL TAILCALL RETURN FORLOOP FORPREP TFORLOOP SETLIST CLOSE CLOSURE VARARG').split()
OP = {n: i for i, n in enumerate(OPS)}
JUMPS = {OP[n] for n in ('JMP', 'FORLOOP', 'FORPREP', 'TFORLOOP', 'LOADBOOL', 'EQ', 'LT', 'LE', 'TEST', 'TESTSET')}


class _Reader:
    def __init__(self, data):
        self.data, self.pos = data, 0

    def take(self, n):
        value = self.data[self.pos:self.pos+n]
        if len(value) != n:
            raise ValueError('Truncated Lua bytecode')
        self.pos += n
        return value

    def u8(self): return self.take(1)[0]
    def i32(self): return struct.unpack('<i', self.take(4))[0]
    def u32(self): return struct.unpack('<I', self.take(4))[0]

    def string(self):
        size = struct.unpack('<Q', self.take(8))[0]
        return None if size == 0 else self.take(size)[:-1]


def _read(r):
    f = {'source': r.string(), 'line': r.i32(), 'lastline': r.i32(),
         'nups': r.u8(), 'nparams': r.u8(), 'vararg': r.u8(), 'maxstack': r.u8()}
    f['code'] = [r.u32() for _ in range(r.i32())]
    constants = []
    for _ in range(r.i32()):
        kind = r.u8()
        if kind == 0: constants.append(None)
        elif kind == 1: constants.append(bool(r.u8()))
        elif kind == 3: constants.append(struct.unpack('<f', r.take(4))[0])
        elif kind == 4: constants.append(r.string())
        else: raise ValueError(f'Unknown Lua constant type {kind}')
    f['k'] = constants
    f['p'] = [_read(r) for _ in range(r.i32())]
    f['lineinfo'] = [r.i32() for _ in range(r.i32())]
    f['locvars'] = [[r.string(), r.i32(), r.i32()] for _ in range(r.i32())]
    f['upvals'] = [r.string() for _ in range(r.i32())]
    return f


def _string(s):
    return struct.pack('<Q', 0) if s is None else struct.pack('<Q', len(s)+1) + s + b'\0'


def _write(f):
    out = [_string(f['source']), struct.pack('<ii4B', f['line'], f['lastline'], f['nups'],
                                             f['nparams'], f['vararg'], f['maxstack'])]
    out.append(struct.pack('<i', len(f['code'])) + b''.join(struct.pack('<I', c) for c in f['code']))
    out.append(struct.pack('<i', len(f['k'])))
    for value in f['k']:
        if value is None: out.append(b'\0')
        elif isinstance(value, bool): out.append(bytes([1, value]))
        elif isinstance(value, float): out.append(b'\3' + struct.pack('<f', value))
        else: out.append(b'\4' + _string(value))
    out.append(struct.pack('<i', len(f['p'])) + b''.join(_write(p) for p in f['p']))
    out.append(struct.pack('<i', len(f['lineinfo'])) + b''.join(struct.pack('<i', x) for x in f['lineinfo']))
    out.append(struct.pack('<i', len(f['locvars'])))
    for name, start, end in f['locvars']:
        out.append(_string(name) + struct.pack('<ii', start, end))
    out.append(struct.pack('<i', len(f['upvals'])) + b''.join(_string(u) for u in f['upvals']))
    return b''.join(out)


def load(data):
    if data[:len(HEADER)] != HEADER:
        raise ValueError('Not a Dunia Lua 5.1 chunk')
    r = _Reader(data)
    r.pos = len(HEADER)
    main = _read(r)
    if r.pos != len(data):
        raise ValueError('Trailing data after Lua chunk')
    return main


def save(main):
    return HEADER + _write(main)


# Lua 5.1 instruction layout: op 6 bits, A 8, C 9, B 9; Bx 18; sBx biased by 131071.
def _op(i): return i & 63
def _a(i): return (i >> 6) & 255
def _b(i): return (i >> 23) & 511
def _c(i): return (i >> 14) & 511
def _bx(i): return i >> 14
def _abc(op, a, b, c): return OP[op] | a << 6 | c << 14 | b << 23
def _abx(op, a, bx): return OP[op] | a << 6 | bx << 14
def _asbx(op, a, sbx): return _abx(op, a, sbx + 131071)


def export_function(main, name):
    """The prototype the main chunk assigns to export.<name>."""
    code, k, found = main['code'], main['k'], []
    for pc in range(len(code)-1):
        closure, store = code[pc], code[pc+1]
        if _op(closure) != OP['CLOSURE'] or _op(store) != OP['SETTABLE'] or _c(store) != _a(closure):
            continue
        key = _b(store)
        if key & 256:
            hit = k[key & 255] == name
        else:
            # Past 256 constants the key is LOADKed into a register first.
            load_key = code[pc-1] if pc else 0
            hit = _op(load_key) == OP['LOADK'] and _a(load_key) == key and k[_bx(load_key)] == name
        if hit:
            found.append(_bx(closure))
    if len(found) != 1:
        raise ValueError(f'Cannot locate export.{name.decode()} uniquely')
    return main['p'][found[0]]


def _constant(f, value):
    for i, existing in enumerate(f['k']):
        if type(existing) is type(value) and existing == value:
            return i
    f['k'].append(value)
    if len(f['k']) > 256:
        raise ValueError('Too many constants for an RK operand')
    return len(f['k'])-1


def add_entity_call(f, function, entity, args):
    """Insert `if self.<entity> then <function>(self.<entity>, *args) end`
    right after the handler's leading `self = self._graph`."""
    code = f['code']
    if f['nparams'] != 1 or _op(code[0]) != OP['GETTABLE'] or _a(code[0]) != 0 or \
            _b(code[0]) != 0 or f['k'][_c(code[0]) & 255] != b'_graph' or not _c(code[0]) & 256:
        raise ValueError('Unexpected handler prologue')
    if function in f['k'] or any(_op(c) in JUMPS for c in code):
        raise ValueError('Handler is not stock')
    base = f['maxstack']
    insert = [
        _abc('GETTABLE', base+1, 0, 256 | _constant(f, entity)),
        _abc('TEST', base+1, 0, 0),  # nil entity: take the jump over the call
        _asbx('JMP', 0, 2 + len(args)),
        _abx('GETGLOBAL', base, _constant(f, function)),
    ]
    insert += [_abx('LOADK', base+2+i, _constant(f, struct.unpack('<f', struct.pack('<f', v))[0]))
               for i, v in enumerate(args)]
    insert.append(_abc('CALL', base, 2 + len(args), 1))
    at = 1
    f['code'] = code[:at] + insert + code[at:]
    if f['lineinfo']:
        f['lineinfo'][at:at] = [f['lineinfo'][at]] * len(insert)
    for var in f['locvars']:
        var[1] += len(insert) if var[1] >= at else 0
        var[2] += len(insert) if var[2] >= at else 0
    f['maxstack'] = base + 2 + len(args)
    if f['maxstack'] > 250:
        raise ValueError('Lua stack too large')
