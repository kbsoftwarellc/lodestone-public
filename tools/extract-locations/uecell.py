import math
import struct

def parse_names(d, count, off):
    names, o = [], off
    for _ in range(count):
        l = struct.unpack_from('<i', d, o)[0]; o += 4
        if l >= 0:
            names.append(d[o:o+l-1].decode('utf8','replace')); o += l
        else:
            names.append(d[o:o-l*2-2].decode('utf-16-le','replace')); o += -l*2
        o += 4
    return names

def parse(pumap):
    """pumap: a .umap/.uasset path, or its bytes (e.g. straight from palpak)."""
    d = bytes(pumap) if isinstance(pumap, (bytes, bytearray)) else open(pumap, 'rb').read()
    i32 = lambda o: struct.unpack_from('<i', d, o)[0]
    i64 = lambda o: struct.unpack_from('<q', d, o)[0]
    assert struct.unpack_from('<I', d, 0)[0] == 0x9E2A83C1
    cv = i32(24); o = 28 + cv*20
    header = i32(o); o += 4
    l = i32(o); o += 4 + l  # package name
    o += 4  # flags
    namecount, nameoff = i32(o), i32(o+4); o += 8
    o += 8  # soft paths
    o += 8  # gatherable
    expcount, expoff = i32(o), i32(o+4); o += 8
    impcount, impoff = i32(o), i32(o+4)
    names = parse_names(d, namecount, nameoff)
    imports = []
    for i in range(impcount):
        b = impoff + i*32
        imports.append(names[i32(b+8)])  # ClassName ... wait: ClassPackage(0,4) ClassName(8,12) Outer(16) ObjectName(20,24)
    # fix: ObjectName at 20
    impnames = []
    for i in range(impcount):
        b = impoff + i*32
        impnames.append((names[i32(b+8)], names[i32(b+20)]))  # (ClassName, ObjectName)
    exports = []
    for i in range(expcount):
        b = expoff + i*96
        exports.append(dict(cls=i32(b), outer=i32(b+12), name=names[i32(b+16)],
                            num=i32(b+20), size=i64(b+28), off=i64(b+36)))
    return d, header, impnames, exports

def clsname(e, impnames):
    c = e['cls']
    if c < 0: return impnames[-c-1][1]
    return f"export#{c}"

# Leading USceneComponent properties (UE 5.1), in unversioned-serialization order.
PHYSICS_VOLUME, ATTACH_PARENT, ATTACH_SOCKET, ATTACH_CHILDREN, CLIENT_CHILDREN, LOCATION, ROTATION, SCALE = range(8)

def unversioned_header(blob):
    """([(property index, is_zero), ...], offset of the first value)."""
    frags, o = [], 0
    while True:
        v = struct.unpack_from('<H', blob, o)[0]; o += 2
        frags.append((v & 0x7F, bool(v & 0x80), v >> 9))   # skip, has zero mask, count
        if v & 0x100:
            break
    nzero = sum(n for _, hz, n in frags if hz)
    mask = 0
    if nzero:
        size = 1 if nzero <= 8 else 2 if nzero <= 16 else 4 * ((nzero + 31) // 32)
        mask = int.from_bytes(blob[o:o+size], 'little'); o += size
    props, idx, bit = [], 0, 0
    for skip, hz, n in frags:
        idx += skip
        for _ in range(n):
            zero = False
            if hz:
                zero = bool(mask >> bit & 1); bit += 1
            props.append((idx, zero)); idx += 1
    return props, o

def scene_component(blob):
    """Stored transform of a plain SceneComponent body: {property index: value}.

    Reads the real RelativeLocation field. first_triple() only guesses: it slides over
    the body byte by byte, and once took header bytes for (-2, 2, 2), which drew an
    Exp Bonus effigy at world origin, inside a mountain, 1.8 km from the real one.
    """
    props, o = unversioned_header(blob)
    out = {}
    for i, zero in props:
        if i > SCALE:
            break
        if i in (LOCATION, ROTATION, SCALE):
            out[i] = (0.0, 0.0, 0.0) if zero else struct.unpack_from('<3d', blob, o)
            o += 0 if zero else 24
        elif i in (ATTACH_CHILDREN, CLIENT_CHILDREN):
            o += 0 if zero else 4 + 4 * struct.unpack_from('<i', blob, o)[0]
        elif i == ATTACH_SOCKET:
            o += 0 if zero else 8
        else:   # PHYSICS_VOLUME, ATTACH_PARENT: object index
            out[i] = 0 if zero else struct.unpack_from('<i', blob, o)[0]
            o += 0 if zero else 4
    return out

def rotate(rot, v):
    """v rotated by an FRotator (pitch, yaw, roll in degrees), as FRotationMatrix does."""
    p, y, r = (math.radians(a) for a in rot)
    sp, cp, sy, cy, sr, cr = math.sin(p), math.cos(p), math.sin(y), math.cos(y), math.sin(r), math.cos(r)
    axes = ((cp*cy, cp*sy, sp),
            (sr*sp*cy - cr*sy, sr*sp*sy + cr*cy, -sr*cp),
            (-(cr*sp*cy + sr*sy), cy*sr - cr*sp*sy, cr*cp))
    return tuple(sum(v[a] * axes[a][k] for a in range(3)) for k in range(3))

def actor_location(actor, children, imps, exports, uexp, header):
    """World position of an actor (1-based export index), or None.

    children: that actor's component exports. A component attached to ANOTHER actor
    stores an offset from it, not a position: the 745 ore and berry spawners made by
    BP_BoxPlacementTool* are like that, and reading the offset as a position put them
    around world origin. Parent transforms are applied here. Roots that are not plain
    SceneComponents still fall back to first_triple().
    """
    body = lambda e: uexp[e['off'] - header: e['off'] - header + e['size']]
    for k in sorted(children, key=lambda e: e['name'] != 'DefaultSceneRoot'):
        if clsname(k, imps) != 'SceneComponent':
            pos = first_triple(body(k))
            if pos:
                return pos
            continue
        c = scene_component(body(k))
        parent = c.get(ATTACH_PARENT, 0)
        if parent > 0 and exports[parent - 1]['outer'] == actor:
            continue   # attached inside its own actor: not the root
        if LOCATION not in c and parent <= 0:
            continue   # no position of its own
        pos = c.get(LOCATION, (0.0, 0.0, 0.0))
        for _ in range(16):
            if parent <= 0:
                return pos
            e = exports[parent - 1]
            if clsname(e, imps) != 'SceneComponent':
                return None   # parent transform not readable here: no position beats a wrong one
            q = scene_component(body(e))
            scale = q.get(SCALE, (1.0, 1.0, 1.0))
            turned = rotate(q.get(ROTATION, (0.0, 0.0, 0.0)), tuple(s * x for s, x in zip(scale, pos)))
            pos = tuple(a + b for a, b in zip(q.get(LOCATION, (0.0, 0.0, 0.0)), turned))
            parent = q.get(ATTACH_PARENT, 0)
        return None
    return None

def first_triple(blob):
    """A GUESS, for roots scene_component() cannot read: the first 3 little-endian doubles that look like a world position (the root
    component's RelativeLocation, the first FVector in its unversioned body)."""
    for o in range(0, len(blob)-23):
        v = struct.unpack_from('<3d', blob, o)
        if all(abs(x) < 2e6 and (x == 0 or abs(x) > 1e-3) for x in v) and any(x != 0 for x in v):
            return v
    return None
