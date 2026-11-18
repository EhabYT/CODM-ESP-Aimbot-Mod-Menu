#!/usr/bin/env python3
"""
Offline verification of the assumptions the direct il2cpp resolver makes.

The resolver (app/src/main/jni/Il2CppDirect.cpp) does not use hardcoded
offsets for the metadata - it searches for the Il2CppMetadataRegistration
inside the runtime library and reads the type table from it. The layout it
expects is:

    +0   genericClassesCount      +48  typesCount
    +8   genericClasses           +56  types            (Il2CppType**)
    +16  genericInstsCount        +64  methodSpecsCount
    +24  genericInsts             +72  methodSpecs
    +32  genericMethodTableCount  +80  fieldOffsetsCount
    +40  genericMethodTable       +88  fieldOffsets
                                  +96  typeDefinitionsSizesCount
                                 +104 typeDefinitionsSizes

and it reads the class name from the object of the class, which is expected
at a fixed offset inside Il2CppClass.

This script proves both against the real library of the game:

    python tools/analyze_il2cpp_metadata.py path/to/libunity.so

Nothing is executed, nothing is modified - the library is parsed as a file
and the relocations are applied by hand, the same way the loader does it
before the process starts.
"""

import struct
import sys

PT_LOAD = 1
PF_W = 0x2
PF_X = 0x1
SHT_RELA = 4
R_AARCH64_RELATIVE = 1027
R_AARCH64_ABS64 = 257
R_AARCH64_GLOB_DAT = 1025

LIB_LIMIT = 0x10000000          # the runtime library is far below this


class Elf64:
    def __init__(self, path):
        self.path = path
        with open(path, "rb") as fh:
            self.data = fh.read()
        d = self.data
        if d[:4] != b"\x7fELF" or d[4] != 2:
            raise SystemExit("not a 64 bit ELF file")
        (self.e_type, self.e_machine, _ver, self.e_entry, self.e_phoff, self.e_shoff,
         _flags, self.e_ehsize, self.e_phentsize, self.e_phnum, self.e_shentsize,
         self.e_shnum, self.e_shstrndx) = struct.unpack_from("<HHIQQQIHHHHHH", d, 16)

        self.phdrs = []
        for i in range(self.e_phnum):
            off = self.e_phoff + i * self.e_phentsize
            (p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz,
             p_align) = struct.unpack_from("<IIQQQQQQ", d, off)
            self.phdrs.append(dict(type=p_type, flags=p_flags, offset=p_offset,
                                   vaddr=p_vaddr, filesz=p_filesz, memsz=p_memsz))

        raw = []
        for i in range(self.e_shnum):
            off = self.e_shoff + i * self.e_shentsize
            (sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link,
             sh_info, sh_align, sh_entsize) = struct.unpack_from("<IIQQQQIIQQ", d, off)
            raw.append(dict(name=sh_name, type=sh_type, flags=sh_flags, addr=sh_addr,
                            offset=sh_offset, size=sh_size, link=sh_link,
                            info=sh_info, entsize=sh_entsize))
        strtab = raw[self.e_shstrndx]
        self.sections = []
        for s in raw:
            end = d.index(b"\0", strtab["offset"] + s["name"])
            s["sname"] = d[strtab["offset"] + s["name"]:end].decode("ascii", "replace")
            self.sections.append(s)

        # relocation table: r_offset -> addend (the target address of a
        # RELATIVE relocation is exactly what the loader adds to the base)
        self.relocs = {}
        for s in self.sections:
            if s["type"] != SHT_RELA:
                continue
            for off in range(s["offset"], s["offset"] + s["size"], s["entsize"] or 24):
                r_offset, r_info, r_addend = struct.unpack_from("<QQq", d, off)
                rtype = r_info & 0xFFFFFFFF
                if rtype in (R_AARCH64_RELATIVE, R_AARCH64_ABS64, R_AARCH64_GLOB_DAT):
                    self.relocs[r_offset] = r_addend

    def vaddr_to_offset(self, vaddr):
        for p in self.phdrs:
            if p["type"] != PT_LOAD:
                continue
            if p["vaddr"] <= vaddr < p["vaddr"] + p["filesz"]:
                return p["offset"] + (vaddr - p["vaddr"])
        return None

    def read_vaddr(self, vaddr, size):
        off = self.vaddr_to_offset(vaddr)
        if off is None:
            return None
        return self.data[off:off + size]

    def u32_vaddr(self, vaddr):
        b = self.read_vaddr(vaddr, 4)
        return struct.unpack("<I", b)[0] if b and len(b) == 4 else None

    def u64_vaddr(self, vaddr):
        b = self.read_vaddr(vaddr, 8)
        return struct.unpack("<Q", b)[0] if b and len(b) == 8 else None

    def pointer_at(self, vaddr):
        """Value of a pointer stored at vaddr, with the relocation applied."""
        if vaddr in self.relocs:
            return self.relocs[vaddr] & 0xFFFFFFFFFFFFFFFF
        return self.u64_vaddr(vaddr)

    def cstring(self, vaddr, limit=256):
        if not vaddr or vaddr >= LIB_LIMIT:
            return None
        off = self.vaddr_to_offset(vaddr)
        if off is None:
            return None
        end = self.data.find(b"\0", off, off + limit)
        if end < 0:
            return None
        return self.data[off:end].decode("utf-8", "replace")


def scan_count_candidates(elf):
    """Step 1: the loose count heuristics of Il2CppDirect::Init."""
    hits = []
    for pi, p in enumerate(elf.phdrs):
        if p["type"] != PT_LOAD or not (p["flags"] & PF_W):
            continue
        size = p["filesz"]
        if size == 0 or size > 0x10000000:
            continue
        blob = elf.data[p["offset"]:p["offset"] + size]
        for off in range(0, size - 128, 8):
            types_count = struct.unpack_from("<I", blob, off + 48)[0]
            if types_count < 1024 or types_count > 4000000:
                continue
            method_specs = struct.unpack_from("<I", blob, off + 64)[0]
            field_offsets = struct.unpack_from("<I", blob, off + 80)[0]
            type_def_sizes = struct.unpack_from("<I", blob, off + 96)[0]
            if method_specs > 4000000 or field_offsets > 4000000 or type_def_sizes > 4000000:
                continue
            if types_count < type_def_sizes:
                continue
            hits.append(dict(segment=pi, vaddr=p["vaddr"] + off, types=types_count,
                             method_specs=method_specs, field_offsets=field_offsets,
                             type_def_sizes=type_def_sizes))
    return hits


def class_name_at(elf, class_vaddr, name_offset):
    name_ptr = elf.pointer_at(class_vaddr + name_offset)
    name = elf.cstring(name_ptr)
    ns_ptr = elf.pointer_at(class_vaddr + name_offset + 8)
    ns = elf.cstring(ns_ptr)
    if not name or not ns:
        return None
    if not (name[0].isalpha() or name[0] == "_" or name[0] == "<"):
        return None
    if not (ns[0].isalpha() or ns[0] == "_"):
        return None
    return ns, name


def validate_candidate(elf, cand, name_offsets=(0, 8, 16, 24, 32)):
    """Step 2: the strict validation - the one the runtime performs."""
    types_vaddr = elf.pointer_at(cand["vaddr"] + 56)
    if not types_vaddr or types_vaddr >= LIB_LIMIT:
        return None
    for noff in name_offsets:
        ok = 0
        for i in range(8):
            type_vaddr = elf.pointer_at(types_vaddr + i * 8)
            if not type_vaddr or type_vaddr >= LIB_LIMIT:
                break
            data_ptr = elf.pointer_at(type_vaddr)
            if not data_ptr or data_ptr >= LIB_LIMIT:
                break
            if class_name_at(elf, data_ptr, noff):
                ok += 1
        if ok >= 4:
            return dict(types_vaddr=types_vaddr, name_offset=noff, checked=ok)
    return None


def walk_types(elf, types_vaddr, types_count, name_offset):
    classes = {}
    for i in range(types_count):
        type_vaddr = elf.pointer_at(types_vaddr + i * 8)
        if not type_vaddr or type_vaddr >= LIB_LIMIT:
            continue
        data_ptr = elf.pointer_at(type_vaddr)
        if not data_ptr or data_ptr >= LIB_LIMIT:
            continue
        found = class_name_at(elf, data_ptr, name_offset)
        if not found:
            continue
        classes.setdefault(found, data_ptr)
    return classes


def scan_names_near(elf, klass_vaddr, wanted, stride, limit=4096, max_offsets=256):
    """Look for a name string in the records that hang off the class object."""
    for off in range(0, max_offsets, 8):
        ptr = elf.pointer_at(klass_vaddr + off)
        if not ptr or ptr >= LIB_LIMIT:
            continue
        for i in range(limit):
            rec = ptr + i * stride
            name_ptr = elf.pointer_at(rec)
            if not name_ptr or name_ptr >= LIB_LIMIT:
                break
            name = elf.cstring(name_ptr)
            if not name:
                break
            if name == wanted:
                return True
    return False


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    path = sys.argv[1]
    elf = Elf64(path)

    print("file        : %s" % path)
    print("segments    :")
    for i, p in enumerate(elf.phdrs):
        if p["type"] != PT_LOAD:
            continue
        flags = "".join(c for c, b in (("R", 4), ("W", PF_W), ("X", PF_X)) if p["flags"] & b)
        print("  [%2d] vaddr 0x%012x filesz 0x%08x memsz 0x%08x %s"
              % (i, p["vaddr"], p["filesz"], p["memsz"], flags))

    loose = scan_count_candidates(elf)
    print("\nloose count candidates (what the resolver sees first): %d" % len(loose))
    if loose:
        c = loose[0]
        print("  first one: vaddr 0x%012x types=%d methodSpecs=%d fieldOffsets=%d typeDefSizes=%d"
              % (c["vaddr"], c["types"], c["method_specs"], c["field_offsets"], c["type_def_sizes"]))

    verified = []
    for cand in loose:
        v = validate_candidate(elf, cand)
        if v:
            cand.update(v)
            verified.append(cand)
    print("verified candidates (types pointer + 4 readable class names): %d" % len(verified))
    for c in verified[:10]:
        print("  vaddr 0x%012x types=%d methodSpecs=%d fieldOffsets=%d typeDefSizes=%d "
              "types@0x%012x nameOffset=%d"
              % (c["vaddr"], c["types"], c["method_specs"], c["field_offsets"],
                 c["type_def_sizes"], c["types_vaddr"], c["name_offset"]))

    if not verified:
        print("\nno verified registration - the resolver cannot work on this build")
        return 1

    best = max(verified, key=lambda c: c["types"])
    print("\nchosen registration: vaddr 0x%012x" % best["vaddr"])
    labels = [(0, "genericClassesCount"), (8, "genericClasses"), (16, "genericInstsCount"),
              (24, "genericInsts"), (32, "genericMethodTableCount"), (40, "genericMethodTable"),
              (48, "typesCount"), (56, "types"), (64, "methodSpecsCount"), (72, "methodSpecs"),
              (80, "fieldOffsetsCount"), (88, "fieldOffsets"),
              (96, "typeDefinitionsSizesCount"), (104, "typeDefinitionsSizes"),
              (112, "metadataUsagesCount"), (120, "metadataUsages")]
    for off, name in labels:
        raw = elf.u64_vaddr(best["vaddr"] + off)
        value = elf.pointer_at(best["vaddr"] + off)
        print("  +%-4d %-26s raw=0x%016x value=0x%x" % (off, name, raw or 0, value or 0))

    print("\nwalking the type table ...")
    classes = walk_types(elf, best["types_vaddr"], best["types"], best["name_offset"])
    print("classes found: %d" % len(classes))

    wanted = [
        ("GameBase", "Pawn"), ("GameEngine", "BaseWorld"), ("GameEngine", "GamePlay"),
        ("GameEngine", "BaseGame"), ("GameEngine", "PlayerInfo"),
        ("GameEngine", "AttackableTarget"), ("GameEngine", "AttackableTargetInfo"),
        ("UnityEngine", "Camera"), ("UnityEngine", "Transform"),
        ("UnityEngine", "Component"), ("UnityEngine", "Screen"),
    ]
    print("\nclasses the menu resolves:")
    missing = []
    for ns, name in wanted:
        hit = (ns, name) in classes
        print("  %-14s %-22s %s" % (ns, name, "found" if hit else "MISSING"))
        if not hit:
            missing.append((ns, name))
    by_name = {}
    for (ns, name) in classes:
        by_name.setdefault(name, []).append(ns)
    for ns, name in missing:
        alt = by_name.get(name)
        if alt:
            print("  -> '%s' lives in namespace(s): %s" % (name, ", ".join(sorted(set(alt))[:10])))

    fields = [("GameBase", "Pawn", "m_Mesh"), ("GameBase", "Pawn", "m_HeadBone"),
              ("GameBase", "Pawn", "m_IsAlive"), ("GameBase", "Pawn", "m_PlayerInfo"),
              ("GameBase", "BaseGame", "EnemyPawns"), ("GameBase", "BaseGame", "AllPawns"),
              ("GameEngine", "BaseWorld", "m_Game"), ("GameEngine", "BaseWorld", "Instance"),
              ("GameEngine", "PlayerInfo", "m_NickName"), ("GameEngine", "PlayerInfo", "m_PlayerID"),
              ("GameEngine", "AttackableTarget", "m_AttackableInfo"),
              ("GameEngine", "AttackableTargetInfo", "m_Health"),
              ("GameEngine", "AttackableTargetInfo", "m_MaxHealth")]
    print("\nfields the menu resolves:")
    for ns, cls, field in fields:
        klass = classes.get((ns, cls))
        if not klass:
            print("  %-14s %-22s %-20s class missing" % (ns, cls, field))
            continue
        found = scan_names_near(elf, klass, field, 24)
        print("  %-14s %-22s %-20s %s" % (ns, cls, field, "found" if found else "MISSING"))

    methods = [("GameEngine", "GamePlay", "get_LocalPawn"), ("GameBase", "Pawn", "SetAimRotation"),
               ("GameBase", "Pawn", "get_IsFiring"), ("GameBase", "Pawn", "IsAiming"),
               ("UnityEngine", "Camera", "get_main"), ("UnityEngine", "Camera", "WorldToScreenPoint"),
               ("UnityEngine", "Transform", "get_position"), ("UnityEngine", "Component", "get_transform"),
               ("UnityEngine", "Screen", "SetResolution")]
    print("\nmethods the menu resolves:")
    for ns, cls, method in methods:
        klass = classes.get((ns, cls))
        if not klass:
            print("  %-14s %-22s %-22s class missing" % (ns, cls, method))
            continue
        found = scan_names_near(elf, klass, method, 40)
        print("  %-14s %-22s %-22s %s" % (ns, cls, method, "found" if found else "MISSING"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
