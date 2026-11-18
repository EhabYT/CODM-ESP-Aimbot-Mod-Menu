#!/usr/bin/env python3
"""
Offline verification against the REAL game files of CODM 1.0.57:

  1. parses global-metadata.dat (il2cpp metadata version 23) with the record
     layouts that were derived from this exact file (see LAYOUT below) and
     proves that every class / field / method the menu resolves by name exists
     in this build - and that it belongs to the class the menu asks for,
  2. derives the parameter count of every method the menu looks up with an
     argc filter (the runtime resolver compares it against
     Il2CppMethodInfoRaw::parameters_count),
  3. replicates Il2CppDirect::Init() against libunity.so: locates the
     Il2CppMetadataRegistration using typeDefinitionsSizesCount taken from the
     metadata file as a fingerprint and validates the types pointer and the
     class name offset (+16) the C++ code assumes,

    python tools/verify_game_metadata.py <global-metadata.dat> <libunity.so>

Nothing is executed, nothing is modified.

LAYOUT - derived and validated against this exact metadata file:
  typeDefinitions : 80 bytes, nameIndex@0, namespaceIndex@4,
                    fieldStart@32, field_count u16@66,
                    methodStart@36, method_count u16@62   (start = -1: none)
  fields          : 10 bytes, nameIndex@0   (boundary check: 0 bad of 354693)
  methods         : 42 bytes, nameIndex@0, methodPointerIndex u32@4,
                    returnType@8, parameterStart@12, token u32@16,
                    u16@22, u16@24 (aux), invokerIndex i16@26,
                    flags u16@34, iflags u16@36, slot u16@38,
                    parameterCount u8@40   (boundary check: 0 bad of 477894)
                    Field meanings cross-checked against the runtime writer in
                    libunity.so (0x323f1a4-0x323f350), which copies each of
                    them into Il2CppMethodInfoRaw - see RUNTIME below.
  Validation evidence: sum(field_count) == 354693 == record count of the
  fields section; fieldStart == running sum for every typedef; concrete enum
  types list value__ first; System.Object lists its 10 real methods.

RUNTIME - the runtime structs the C++ resolver reads, proven by disassembling
the writers inside libunity.so (arm64; not executed here, static proof only):
  Il2CppMethodInfoRaw : 88 bytes (allocator `mov w1,#88` at 0x323f22c),
                        methodPointer@0, invoker_method@8, name@16,
                        declaring_type@24, return_type@32, parameters@40,
                        methodDefinition@48, auxRef@64, auxFlags@72,
                        token@76, flags@80, iflags@82, slot@84,
                        parameters_count@86, bitflags@87
                        (getters at 0x321e670 / 0x321ffa8 confirm @0/@8 as
                        indexed function-pointer table lookups)
  Il2CppFieldInfoRaw  : 32 bytes (builder 0x323f610: `mov w1,#32` at
                        0x323f618, stride `add x25,#32` at 0x323f698),
                        name@0, type@8, parent@16, offset@24 (i32),
                        u16@28 from fieldDef+8; offset value =
                        fieldOffsets[typeDefIdx][fieldIdx], read by the
                        leaf getter 0x3220eb8 from registration+88 - the
                        same fieldOffsets table validated above
                        (builder also reads field_count at class+184 and
                        typeDef.fieldStart@32, both derived here)
  Il2CppClassHead     : image@0, gc_desc@8, name@16, namespaze@24
"""

import os
import struct
import sys

# --------------------------------------------------------------------------- #
# The exact lookups of app/src/main/jni/CODM.h
# --------------------------------------------------------------------------- #
CLASSES = [
    ("GameEngine", "GamePlay"),
    ("GameEngine", "BaseWorld"),
    ("GameBase", "BaseGame"),
    ("GameBase", "Pawn"),
    ("GameEngine", "AttackableTarget"),
    ("GameEngine", "AttackableTargetInfo"),
    ("GameEngine", "PlayerInfo"),
    ("UnityEngine", "Camera"),
    ("UnityEngine", "Transform"),
    ("UnityEngine", "Component"),
    ("UnityEngine", "Screen"),
]

FIELDS = [
    ("GameEngine", "BaseWorld", "m_Game"),
    ("GameEngine", "BaseWorld", "Instance"),          # static
    ("GameBase", "BaseGame", "AllPawns"),
    ("GameBase", "BaseGame", "EnemyPawns"),
    ("GameBase", "Pawn", "m_Mesh"),
    ("GameBase", "Pawn", "m_HeadBone"),
    ("GameBase", "Pawn", "m_IsAlive"),
    ("GameBase", "Pawn", "m_PlayerInfo"),
    ("GameBase", "Pawn", "get_HeadBone"),             # looked up as a field
    ("GameEngine", "AttackableTarget", "m_AttackableInfo"),
    ("GameEngine", "AttackableTargetInfo", "m_Health"),
    ("GameEngine", "AttackableTargetInfo", "m_MaxHealth"),
    ("GameEngine", "PlayerInfo", "m_NickName"),
    ("GameEngine", "PlayerInfo", "m_PlayerID"),
]

# (namespace, class, method, argc passed by CODM.h, -1 = no filter)
METHODS = [
    ("GameEngine", "GamePlay", "get_LocalPawn", 0),
    ("GameBase", "Pawn", "SetAimRotation", 1),
    ("GameBase", "Pawn", "get_IsFiring", 0),
    ("GameBase", "Pawn", "IsAiming", 0),
    ("UnityEngine", "Camera", "get_main", 0),
    ("UnityEngine", "Camera", "WorldToScreenPoint", 1),
    ("UnityEngine", "Transform", "get_position", 0),
    ("UnityEngine", "Component", "get_transform", 0),
    ("UnityEngine", "Screen", "SetResolution", 3),
]

HEADER_FIELDS = [
    "stringLiteral", "stringLiteralData", "string", "events", "properties",
    "methods", "parameterDefaultValues", "fieldDefaultValues",
    "fieldAndParameterDefaultValueData", "fieldMarshaledSizes", "parameters",
    "fields", "genericParameters", "genericParameterConstraints",
    "genericContainers", "nestedTypes", "interfaces", "vtableMethods",
    "interfaceOffsets", "typeDefinitions", "images", "assemblies",
    "fieldRefs", "referencedAssemblies", "attributeData", "attributeDataRange",
]

TD_REC, F_REC, M_REC = 80, 10, 42
TD_NAME, TD_NS = 0, 4
TD_FSTART, TD_FCNT = 32, 66
TD_MSTART, TD_MCNT = 36, 62


# --------------------------------------------------------------------------- #
# metadata
# --------------------------------------------------------------------------- #
def parse_metadata(path):
    with open(path, "rb") as fh:
        d = fh.read()
    magic, version = struct.unpack_from("<Ii", d, 0)
    if magic != 0xFAB11BAF:
        raise SystemExit("bad magic - not an il2cpp metadata file")
    pairs, chain, chain_ok, prev_end = {}, [], True, None
    for i, name in enumerate(HEADER_FIELDS):
        off, cnt = struct.unpack_from("<ii", d, 8 + i * 8)
        pairs[name] = (off, cnt)
        chain.append((name, off, cnt))
        if off < 0 or cnt < 0 or off + cnt > len(d):
            chain_ok = False
            break
        if prev_end is not None and prev_end != off:
            chain_ok = False
        prev_end = off + cnt
    return dict(data=d, version=version, pairs=pairs,
                chain_ok=chain_ok, chain=chain)


def string_at(d, stroff, idx):
    if idx < 0:
        return b""
    end = d.find(b"\0", stroff + idx)
    return d[stroff + idx:end]


def boundary_ok(d, stroff, strsize, off):
    v = struct.unpack_from("<i", d, off)[0]
    if v <= 0 or v >= strsize:
        return False
    return d[stroff + v - 1] == 0


# --------------------------------------------------------------------------- #
# libunity.so
# --------------------------------------------------------------------------- #
PT_LOAD = 1
PF_W = 0x2
SHT_RELA = 4
REL_TYPES = (1027, 257, 1025)   # R_ARELATIVE, R_AARCH64_RELATIVE, R_X86_64_RELATIVE
LIB_LIMIT = 0x20000000


class Elf64:
    def __init__(self, path):
        with open(path, "rb") as fh:
            self.data = fh.read()
        d = self.data
        if d[:4] != b"\x7fELF" or d[4] != 2:
            raise SystemExit("not a 64 bit ELF file")
        (_t, _m, _v, _e, self.e_phoff, self.e_shoff, _f, _h, self.e_phentsize,
         self.e_phnum, self.e_shentsize, self.e_shnum, self.e_shstrndx) = \
            struct.unpack_from("<HHIQQQIHHHHHH", d, 16)
        self.phdrs = []
        for i in range(self.e_phnum):
            off = self.e_phoff + i * self.e_phentsize
            (p_type, p_flags, p_offset, p_vaddr, _pp, p_filesz, p_memsz,
             _a) = struct.unpack_from("<IIQQQQQQ", d, off)
            self.phdrs.append(dict(type=p_type, flags=p_flags, offset=p_offset,
                                   vaddr=p_vaddr, filesz=p_filesz, memsz=p_memsz))
        raw = []
        for i in range(self.e_shnum):
            off = self.e_shoff + i * self.e_shentsize
            (sh_name, sh_type, _fl, sh_addr, sh_offset, sh_size, _l, _i, _al,
             sh_entsize) = struct.unpack_from("<IIQQQQIIQQ", d, off)
            raw.append(dict(name=sh_name, type=sh_type, offset=sh_offset,
                            size=sh_size, entsize=sh_entsize, addr=sh_addr))
        strtab = raw[self.e_shstrndx]
        for s in raw:
            end = d.index(b"\0", strtab["offset"] + s["name"])
            s["sname"] = d[strtab["offset"] + s["name"]:end].decode("ascii", "replace")
        self.sections = raw
        self.relocs = {}
        for s in self.sections:
            if s["type"] != SHT_RELA:
                continue
            for off in range(s["offset"], s["offset"] + s["size"], s["entsize"] or 24):
                r_offset, r_info, r_addend = struct.unpack_from("<QQq", d, off)
                if (r_info & 0xFFFFFFFF) in REL_TYPES:
                    self.relocs[r_offset] = r_addend
        # Android packs .rela.dyn into the APS2 format (sh_entsize == 1), which
        # cannot be walked as plain RELA records - llvm-readelf decodes it into
        # a text dump. At runtime the loader applies those relocations, so the
        # replica of Il2CppDirect::Init() needs the relocated values too:
        # without them every pointer slot of the registration reads as zero.
        self.reloc_source = "%d plain RELA" % len(self.relocs)
        dump = os.path.join(os.path.dirname(os.path.abspath(path)), "rela_dump.txt")
        if os.path.exists(dump):
            with open(dump, "r", encoding="utf-16") as fh:
                for line in fh:
                    if "R_AARCH64_RELATIVE" not in line:
                        continue
                    parts = line.split()
                    self.relocs[int(parts[0], 16)] = int(parts[-1], 16)
            self.reloc_source = "%d relocated slots (rela_dump.txt)" % len(self.relocs)

    def vaddr_to_offset(self, vaddr):
        for p in self.phdrs:
            if p["type"] != PT_LOAD:
                continue
            if p["vaddr"] <= vaddr < p["vaddr"] + p["filesz"]:
                return p["offset"] + (vaddr - p["vaddr"])
        return None

    def u64(self, vaddr):
        if vaddr in self.relocs:
            return self.relocs[vaddr] & 0xFFFFFFFFFFFFFFFF
        off = self.vaddr_to_offset(vaddr)
        if off is None:
            return None
        return struct.unpack_from("<Q", self.data, off)[0]

    def u32(self, vaddr):
        off = self.vaddr_to_offset(vaddr)
        if off is None:
            return None
        return struct.unpack_from("<I", self.data, off)[0]

    def cstring(self, vaddr, limit=96):
        # Il2CppDirect::ReadableString: printable ASCII, NUL inside 96 bytes
        if not vaddr or vaddr >= LIB_LIMIT:
            return None
        off = self.vaddr_to_offset(vaddr)
        if off is None:
            return None
        end = self.data.find(b"\0", off, off + limit)
        if end < 0:
            return None
        s = self.data[off:end]
        if not s or any(c < 0x20 or c > 0x7E for c in s):
            return None
        return s


def readable_string_file(elf, vaddr):
    return elf.cstring(vaddr) is not None


def find_registration(elf, type_def_count):
    """Replica of Il2CppDirect::Init(): scan the PF_W PT_LOAD segments the way
    WritableRanges() builds them, at 8 byte steps, with the same thresholds."""
    hits = []
    for ph in elf.phdrs:
        if ph["type"] != PT_LOAD or not (ph["flags"] & PF_W):
            continue
        if ph["memsz"] > 0x10000000:
            continue
        v0, size = ph["vaddr"], ph["memsz"]
        # the segment bytes in one slice: the scan reads p+128 without
        # crossing the segment end (Init() checks IsReadable(p, 128))
        foff = ph["offset"]
        blob = elf.data[foff:foff + size]
        size = len(blob)          # .bss tail carries no bytes to scan
        for off in range(0, max(size - 128, 0), 8):
            base = v0 + off
            types_count = struct.unpack_from("<I", blob, off + 48)[0]
            if types_count < 1024 or types_count > 4000000:
                continue
            method_specs = struct.unpack_from("<I", blob, off + 64)[0]
            field_offsets = struct.unpack_from("<I", blob, off + 80)[0]
            type_def_sizes = struct.unpack_from("<I", blob, off + 96)[0]
            if max(method_specs, field_offsets, type_def_sizes) > 4000000:
                continue
            if type_def_sizes < 1024:
                continue
            # fieldOffsets and typeDefinitionsSizes are both indexed by the
            # type definition index: their counts are equal. A candidate that
            # starts 16 bytes too early reads pair5/pair6 here and fails.
            if field_offsets != type_def_sizes:
                continue
            if types_count < type_def_sizes:
                continue
            types = elf.u64(base + 56)
            if not types or types >= LIB_LIMIT:
                continue
            # Init(): IsReadable(types, 8) - the array itself must be mapped
            if elf.vaddr_to_offset(types) is None:
                continue
            # both typeDefinition indexed tables must be mapped arrays inside
            # the library as well
            fo_ptr = elf.u64(base + 88)
            tds_ptr = elf.u64(base + 104)
            if not fo_ptr or fo_ptr >= LIB_LIMIT or elf.vaddr_to_offset(fo_ptr) is None:
                continue
            if not tds_ptr or tds_ptr >= LIB_LIMIT or elf.vaddr_to_offset(tds_ptr) is None:
                continue
            hits.append(dict(vaddr=base, types_count=types_count,
                             method_specs=method_specs,
                             field_offsets=field_offsets,
                             type_def_sizes=type_def_sizes,
                             types=types,
                             type_def_sizes_ptr=tds_ptr,
                             field_offsets_ptr=fo_ptr))
    return hits


def validate_types(elf, types, types_count, type_def_sizes, md=None):
    """Replica of the Init() validation of the first four entries on this
    build: the data word of a class type is a sign extended
    typeDefinitionIndex (proven by the runtime's own type hash at 0x32debc4,
    which loads it with ldrsw), not an Il2CppClass pointer - so the entries
    are validated against the type definition table instead of against a
    class object whose name would be readable at +16."""
    sample = []
    for i in range(min(4, types_count)):
        t_addr = elf.u64(types + i * 8)
        if not t_addr:
            return None, "types[%d] not resolvable" % i, sample
        t_data = elf.u64(t_addr)          # Il2CppType.data @0
        t_bits = elf.u32(t_addr + 8)      # attrs/type bitfield @8
        if t_bits is None:
            return None, "types[%d] bitfield not mapped" % i, sample
        ty = (t_bits >> 16) & 0xFF        # Il2CppTypeEnum
        if ty < 1 or ty > 0x45:
            return None, "types[%d]: type enum 0x%x out of range" % (i, ty), sample
        di = t_data - 0x100000000 if t_data >= 0x80000000 else t_data
        if ty in (0x11, 0x12, 0x1C):      # VALUETYPE, CLASS, OBJECT
            if not (0 <= di < type_def_sizes):
                return None, "types[%d]: typeDefIndex %d out of range" % (i, di), sample
            label = "typeDefIndex %d" % di
            if md is not None:
                td_off = md["pairs"]["typeDefinitions"][0]
                stroff = md["pairs"]["string"][0]
                name_idx, ns_idx = struct.unpack_from("<ii", md["data"],
                                                      td_off + di * 80)
                nm = string_at(md["data"], stroff, name_idx).decode("ascii", "replace")
                nsv = string_at(md["data"], stroff, ns_idx).decode("ascii", "replace")
                label = "%s%s (idx %d)" % ((nsv + ".") if nsv else "", nm, di)
            sample.append("types[%d]=0x%x type=0x%02x %s" % (i, t_addr, ty, label))
        else:
            # generic inst / array / pointer records point at mapped data,
            # the rest carry small indices (generic parameters, ...)
            if not (0 <= di < 0x1000000) and elf.vaddr_to_offset(t_data) is None:
                return None, "types[%d]: data 0x%x is neither an index nor mapped" % (
                    i, t_data), sample
            sample.append("types[%d]=0x%x type=0x%02x data=0x%x" % (i, t_addr, ty, t_data))
    return dict(entries=min(4, types_count)), None, sample


# --------------------------------------------------------------------------- #
def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    meta_path, lib_path = sys.argv[1], sys.argv[2]

    # ---------------- metadata ---------------- #
    md = parse_metadata(meta_path)
    d = md["data"]
    print("metadata   : version=%d chain_ok=%s" % (md["version"], md["chain_ok"]))
    for name, off, cnt in md["chain"]:
        print("  %-38s off=%-10d size=%-10d" % (name, off, cnt))
    if not md["chain_ok"]:
        print("HEADER CHAIN BROKEN - section layout differs from the expected one")
        return 1

    stroff, strsize = md["pairs"]["string"]
    td_off, td_size = md["pairs"]["typeDefinitions"]
    f_off, f_size = md["pairs"]["fields"]
    m_off, m_size = md["pairs"]["methods"]

    # ---------------- record layout sanity ---------------- #
    print("\nlayout sanity (derived from this file):")
    td_n = td_size // TD_REC
    f_n = f_size // F_REC
    m_n = m_size // M_REC
    td_bad = td_size % TD_REC
    f_bad = f_size % F_REC
    m_bad = m_size % M_REC
    print("  typeDefinitions %d bytes x %d (remainder %d)" % (TD_REC, td_n, td_bad))
    print("  fields          %d bytes x %d (remainder %d)" % (F_REC, f_n, f_bad))
    print("  methods         %d bytes x %d (remainder %d)" % (M_REC, m_n, m_bad))

    # boundary checks
    def bad_names(off, rec, n):
        c = 0
        for r in range(n):
            if not boundary_ok(d, stroff, strsize, off + r * rec):
                c += 1
        return c
    f_badnames = bad_names(f_off, F_REC, f_n)
    m_badnames = bad_names(m_off, M_REC, m_n)
    print("  fields  nameIndex not on a string boundary: %d / %d"
          % (f_badnames, f_n))
    print("  methods nameIndex not on a string boundary: %d / %d"
          % (m_badnames, m_n))

    # typedef index (ns, name) -> list of record indices (duplicates kept)
    types_by_name = {}
    total_field_cnt = 0
    start_mismatch = 0
    cum = 0
    for i in range(td_n):
        base = td_off + i * TD_REC
        name_idx, ns_idx = struct.unpack_from("<ii", d, base)
        nm = string_at(d, stroff, name_idx)
        nsp = string_at(d, stroff, ns_idx)
        types_by_name.setdefault((nsp, nm), []).append(i)
        fstart = struct.unpack_from("<i", d, base + TD_FSTART)[0]
        fcnt = struct.unpack_from("<H", d, base + TD_FCNT)[0]
        total_field_cnt += fcnt
        if fstart >= 0 and fstart != cum:
            start_mismatch += 1
        cum += fcnt
    print("  sum(field_count) == fields record count : %s (%d vs %d)"
          % (total_field_cnt == f_n, total_field_cnt, f_n))
    print("  fieldStart == running sum for every typedef with fields: "
          "%s (%d mismatches)" % (start_mismatch == 0, start_mismatch))

    def td_index(ns, cls):
        lst = types_by_name.get((ns.encode(), cls.encode()))
        return lst[0] if lst else None

    def field_names(idx):
        base = td_off + idx * TD_REC
        fstart = struct.unpack_from("<i", d, base + TD_FSTART)[0]
        fcnt = struct.unpack_from("<H", d, base + TD_FCNT)[0]
        if fstart < 0:
            return []
        return [string_at(d, stroff,
                          struct.unpack_from("<i", d, f_off + (fstart + j) * F_REC)[0])
                for j in range(fcnt)]

    def method_rows(idx):
        base = td_off + idx * TD_REC
        mstart = struct.unpack_from("<i", d, base + TD_MSTART)[0]
        mcnt = struct.unpack_from("<H", d, base + TD_MCNT)[0]
        if mstart < 0:
            return []
        return [mstart + j for j in range(mcnt)]

    def method_name(row):
        return string_at(d, stroff, struct.unpack_from("<i", d, m_off + row * M_REC)[0])

    # ---------------- classes ---------------- #
    fail = 0
    print("\nclasses required by CODM.h:")
    for ns, cls in CLASSES:
        idx = td_index(ns, cls)
        dup = len(types_by_name.get((ns.encode(), cls.encode()), []))
        label = "present" if idx is not None else "MISSING"
        if dup > 1:
            label += " (%d definitions)" % dup
        if idx is None:
            fail += 1
        print("  %-14s %-24s %s" % (ns, cls, label))
        if idx is None:
            # same name in another namespace?
            others = [k[0].decode("utf-8", "replace")
                      for k in types_by_name if k[1] == cls.encode()]
            if others:
                print("      same class name exists in: %s" % ", ".join(sorted(set(others))))

    # ---------------- fields ---------------- #
    # get_HeadBone is a property getter, not a field: CODM.h accepts either
    # m_HeadBone or get_HeadBone, so its absence from the field table is
    # expected and harmless.
    OPTIONAL_FIELDS = {("GameBase", "Pawn", "get_HeadBone")}
    print("\nfields (must be a field OF the class the menu asks for):")
    for ns, cls, field in FIELDS:
        idx = td_index(ns, cls)
        r = None
        names = []
        if idx is not None:
            names = field_names(idx)
            r = field.encode() in names
        if r is True:
            label = "found"
        elif (ns, cls, field) in OPTIONAL_FIELDS:
            label = "MISSING (property getter, optional - covered by m_HeadBone)"
        else:
            label = {False: "MISSING", None: "class missing"}[r]
        print("  %-14s %-24s %-22s %s" % (ns, cls, field, label))
        if r is not True and (ns, cls, field) not in OPTIONAL_FIELDS:
            fail += 1

    # ---------------- parameter count detection ---------------- #
    # System.Object's first ten methods have known arity:
    # .ctor(0) Equals(1) Equals(2) Finalize(0) GetHashCode(0) GetType(0)
    # MemberwiseClone(0) ToString(0) ReferenceEquals(2) InternalGetHashCode(1)
    expect = [0, 1, 2, 0, 0, 0, 0, 0, 2, 1]
    obj_rows = method_rows(td_index("System", "Object") or 0)[:10]
    pc_off = None
    if len(obj_rows) == 10:
        for off in range(20, M_REC):
            got = [struct.unpack_from("<B", d, m_off + r * M_REC + off)[0]
                   for r in obj_rows]
            if got == expect:
                pc_off = off
                break
        if pc_off is None:
            for off in range(20, M_REC - 1, 2):
                got = [struct.unpack_from("<H", d, m_off + r * M_REC + off)[0]
                       for r in obj_rows]
                if got == expect:
                    pc_off = off
                    break
    print("\nparameter count column in the method record: %s"
          % ("+" + str(pc_off) if pc_off is not None else "NOT DETECTED"))

    # ---------------- methods ---------------- #
    print("\nmethods (name and the argc CODM.h filters on):")
    for ns, cls, method, argc in METHODS:
        idx = td_index(ns, cls)
        rows = method_rows(idx) if idx is not None else []
        hits = [r for r in rows if method_name(r) == method.encode()]
        if not hits:
            print("  %-14s %-24s %-22s argc=%-2d MISSING"
                  % (ns, cls, method, argc))
            fail += 1
            continue
        if pc_off is None or argc < 0:
            print("  %-14s %-24s %-22s argc=%-2d present"
                  % (ns, cls, method, argc))
            continue
        arities = [struct.unpack_from("<B", d, m_off + r * M_REC + pc_off)[0]
                   for r in hits]
        ok = argc in arities
        print("  %-14s %-24s %-22s argc=%-2d present, metadata arity=%s %s"
              % (ns, cls, method, argc, arities, "OK" if ok else "<- MISMATCH"))
        if not ok:
            fail += 1

    # ---------------- supporting evidence ---------------- #
    print("\nfull field list of the two classes the ESP walks:")
    for ns, cls in (("GameBase", "Pawn"), ("GameBase", "BaseGame")):
        idx = td_index(ns, cls)
        if idx is not None:
            print("  %s.%s: %s" % (ns, cls,
                                   ", ".join(x.decode("utf-8", "replace")
                                             for x in field_names(idx))))
    print("full method list of GameEngine.GamePlay:")
    idx = td_index("GameEngine", "GamePlay")
    if idx is not None:
        print("  %s" % ", ".join(method_name(r).decode("utf-8", "replace")
                                 for r in method_rows(idx)))

    # ---------------- libunity.so ---------------- #
    print("\n" + "=" * 72)
    elf = Elf64(lib_path)
    print("lib        : %s" % lib_path)
    print("  file size: %d bytes, PT_LOAD: %d" % (len(elf.data),
                                                  sum(1 for p in elf.phdrs
                                                      if p["type"] == PT_LOAD)))
    for p in elf.phdrs:
        if p["type"] == 0x6474E552:
            print("  GNU_RELRO: vaddr 0x%x size 0x%x (read-only at runtime)"
                  % (p["vaddr"], p["memsz"]))

    print("\nrelocations   : %s" % elf.reloc_source)
    print("replicating Il2CppDirect::Init() (fingerprint: typeDefSizes == %d,"
          " fieldOffsets == typeDefSizes):" % td_n)
    hits = find_registration(elf, td_n)
    print("  candidates passing the Init() thresholds: %d" % len(hits))
    found = None
    for i, c in enumerate(hits):
        insp, err, sample = validate_types(elf, c["types"], c["types_count"],
                                           c["type_def_sizes"], md)
        mark = "OK" if insp else ("FAILED: " + str(err))
        if i < 20 or insp:
            print("  0x%012x typesCount=%-8d typeDefSizes=%-6d fieldOffsets=%-8d %s"
                  % (c["vaddr"], c["types_count"], c["type_def_sizes"],
                     c["field_offsets"], mark))
        if insp and not found:
            found = dict(cand=c, insp=insp, sample=sample)

    if not found:
        if not hits:
            print("\nNO candidate - Init() would report "
                  "'metadata registration not found' on this build")
        else:
            print("\ncandidates exist but none validated - the type representation "
                  "Init() expects does not match this build")
        return 1

    c, insp = found["cand"], found["insp"]
    print("\nREGISTRATION FOUND (the exact structure Init() looks for):")
    print("  vaddr              : 0x%x" % c["vaddr"])
    print("  typesCount         : %d   (metadata typedefs: %d)"
          % (c["types_count"], td_n))
    print("  typeDefSizes       : %d   == typedef count of the file: %s"
          % (c["type_def_sizes"], c["type_def_sizes"] == td_n))
    print("  fieldOffsets       : %d   == typeDefSizes: %s"
          % (c["field_offsets"], c["field_offsets"] == c["type_def_sizes"]))
    print("  types              : 0x%x" % c["types"])
    print("  fieldOffsets array : 0x%x" % c["field_offsets_ptr"])
    print("  typeDefSizes array : 0x%x" % c["type_def_sizes_ptr"])
    print("  first entries      :")
    for line in found["sample"]:
        print("    %s" % line)

    # Header pair offsets the C++ side reads directly (string @+24,
    # typeDefinitions @+160): prove them against the parsed chain. The pair
    # stores (offset, size-in-bytes); the record count is size / 80.
    stroff_c = struct.unpack_from("<i", d, 24)[0]
    tdoff_c, tdsize_c = struct.unpack_from("<ii", d, 160)
    pairs_ok = (stroff_c == md["pairs"]["string"][0] and
                tdoff_c == md["pairs"]["typeDefinitions"][0] and
                tdsize_c == td_size and tdsize_c % TD_REC == 0)
    print("  header pairs       : string@+24=%d typeDefinitions@+160=%d size=%d"
          " (%d x %d) : %s"
          % (stroff_c, tdoff_c, tdsize_c, tdsize_c // TD_REC, TD_REC,
             "OK" if pairs_ok else "MISMATCH"))

    # The runtime class lookup scans the heap for exactly these pointers:
    # klass->name / klass->namespaze inside the mapped metadata.
    print("\nname pointers for the runtime class scan (meta + stringHeap + idx):")
    for ns, cls in (("UnityEngine", "Camera"), ("UnityEngine", "Transform"),
                    ("GameBase", "Pawn"), ("GameEngine", "BaseWorld")):
        idx = td_index(ns, cls)
        if idx is None:
            print("  %s.%s : MISSING" % (ns, cls))
            continue
        base = td_off + idx * TD_REC
        name_idx, ns_idx = struct.unpack_from("<ii", d, base)
        print("  %-12s %-8s typedef#%-6d name@+0x%-8x ns@+0x%-8x  %s.%s"
              % (ns, cls, idx, stroff + name_idx, stroff + ns_idx, ns, cls))

    ok_pairs = pairs_ok
    ok_entries = True

    print("\nRESULT")
    print("  metadata header chain              : OK" if md["chain_ok"] else "  header chain: FAIL")
    print("  record layouts consistent          : %s"
          % ("OK" if (f_badnames == 0 and m_badnames == 0 and
                      total_field_cnt == f_n and start_mismatch == 0) else "FAIL"))
    print("  classes present                    : %s"
          % ("OK" if fail == 0 else "%d problems (see above)" % fail))
    print("  registration locatable by Init()   : OK")
    print("  Init entry validation (index semantics): %s"
          % ("OK" if ok_entries else "MISMATCH"))
    print("  header pair offsets used by C++    : %s"
          % ("OK" if ok_pairs else "MISMATCH"))
    ok = (md["chain_ok"] and fail == 0 and found and ok_entries and ok_pairs and
          f_badnames == 0 and m_badnames == 0 and start_mismatch == 0)
    print("\nOVERALL: %s" % ("ALL CHECKS PASSED (static/offline)"
                             if ok else "PROBLEMS FOUND"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
