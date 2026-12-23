#!/usr/bin/env python3
"""Function alignment between ground-truth bitcode and lifted IR.

For one binary:

* parse the standalone ``.debug`` ELF with ``pyelftools`` -- the
  ``.symtab`` STT_FUNC symbols give address/size/name for every
  function and the DWARF ``DW_TAG_compile_unit`` /
  ``DW_TAG_subprogram`` DIEs give the source file (CU) per address;
* resolve each CU to a GT ``.gt.bc`` either through a
  ``gt_manifest.json`` (``tus`` entries map a source file to its
  bitcode) or, in single-file mode, use the one ``--gt-bc`` for every
  function;
* scan ``lifted.ll`` for defines and match them 1-to-1:
  ``@FUN_<hex>`` by address, named defines (``@main`` ...) by symbol
  name.  A candidate counts as *matched* only when the name really is
  a ``define`` in the GT bitcode (separating program functions from
  linker/PLT thunks).

Categories: ``matched``, ``missing_in_lifted``, ``extra_in_lifted``,
``crt_skipped`` (plus ``non_gt_symtab_funcs``).

Usage as a library is preferred (see ``native-sem-equiv-verify.py``);
a standalone CLI writes one ``alignment.json``::

    python3 -m sem_equiv.align --lifted lifted.ll --debug-elf bin.debug \
        --gt-manifest gt_manifest.json --out alignment.json
    python3 -m sem_equiv.align --lifted lifted.ll --debug-elf bin.debug \
        --gt-bc prog.gt.bc --out alignment.json
"""

import argparse
import collections
import json
import os
import re
import subprocess
import threading

from elftools.elf.elffile import ELFFile



# Configurable tool path (the CLI sets this from its config).
LLVM_DIS = os.environ.get(
    "SEM_EQUIV_LLVM_DIS", "/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-dis")


def configure_tools(llvm_dis_path=None):
    global LLVM_DIS
    if llvm_dis_path:
        LLVM_DIS = llvm_dis_path
    return LLVM_DIS


class BoundedCache:
    """Thread-safe bounded LRU cache with single-flight computation.

    ``get_or_compute(key, compute)`` avoids duplicate work when several
    threads request the same missing key concurrently: one thread runs
    ``compute`` while the others wait on an event.  If ``cacheable``
    rejects the result (for example a timeout or ``llvm-dis`` failure),
    the value is returned without being stored so later calls retry
    exactly like the uncached code path.
    """

    def __init__(self, maxsize=512):
        self.maxsize = max(1, int(maxsize))
        self._data = collections.OrderedDict()
        self._pending = {}
        self._lock = threading.Lock()

    def clear(self):
        with self._lock:
            self._data.clear()

    def __len__(self):
        with self._lock:
            return len(self._data)

    def __contains__(self, key):
        with self._lock:
            return key in self._data

    def get(self, key, default=None):
        with self._lock:
            try:
                value = self._data[key]
            except KeyError:
                return default
            self._data.move_to_end(key)
            return value

    def put(self, key, value):
        with self._lock:
            self._data[key] = value
            self._data.move_to_end(key)
            while len(self._data) > self.maxsize:
                self._data.popitem(last=False)

    def get_or_compute(self, key, compute, cacheable=None):
        while True:
            with self._lock:
                if key in self._data:
                    value = self._data[key]
                    self._data.move_to_end(key)
                    return value
                event = self._pending.get(key)
                owner = event is None
                if owner:
                    event = threading.Event()
                    self._pending[key] = event
            if owner:
                try:
                    value = compute()
                except BaseException:
                    with self._lock:
                        self._pending.pop(key, None)
                        event.set()
                    raise
                store = cacheable(value) if cacheable is not None else True
                with self._lock:
                    self._pending.pop(key, None)
                    if store:
                        self._data[key] = value
                        self._data.move_to_end(key)
                        while len(self._data) > self.maxsize:
                            self._data.popitem(last=False)
                    event.set()
                return value
            event.wait()


# Bounded shared caches for GT bitcode disassembly and define parsing.
_BC_DISASSEMBLY_CACHE = BoundedCache(maxsize=512)
_bc_define_cache = BoundedCache(maxsize=512)
_DEFINE_LINE_RE = re.compile(r'@("?)([A-Za-z0-9_.$-]+)\1\(')


def _bc_raw_cache_key(bc_path, llvm_dis=None):
    """Stable cache key ``(abs_path, size, mtime_ns, tool)`` or None."""
    if not bc_path:
        return None
    tool = llvm_dis or LLVM_DIS
    try:
        st = os.stat(bc_path)
    except OSError:
        return None
    return (os.path.abspath(bc_path), st.st_size, st.st_mtime_ns, tool)


def bc_disassembly(bc_path, llvm_dis=None, timeout=None):
    """Cached ``llvm-dis <bc> -o -`` text, or None on failure.

    The key includes the absolute path, file size/mtime and the
    ``llvm-dis`` tool path so changed bitcode or reconfigured tools
    never reuse stale output.  Failures/timeouts are not cached.
    """
    key = _bc_raw_cache_key(bc_path, llvm_dis)
    if key is None:
        return None
    tool = llvm_dis or LLVM_DIS

    def _compute():
        try:
            r = subprocess.run(
                [tool, bc_path, "-o", "-"],
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                timeout=timeout,
            )
        except Exception:
            return None
        if r.returncode != 0:
            return None
        return r.stdout

    return _BC_DISASSEMBLY_CACHE.get_or_compute(
        key, _compute, cacheable=lambda value: value is not None)


def clear_bc_caches():
    """Drop all module-level GT bitcode caches (primarily for tests)."""
    _BC_DISASSEMBLY_CACHE.clear()
    _bc_define_cache.clear()


clear_caches = clear_bc_caches



CRT_NAMES = {
    "_start",
    "deregister_tm_clones",
    "register_tm_clones",
    "__do_global_dtors_aux",
    "frame_dummy",
    "_init",
    "_fini",
}

DEFINE_RE = re.compile(
    r'^define\b.*?@("(?:[^"]+)"|([A-Za-z_.$][A-Za-z0-9_.$-]*))\s*\(',
    re.M,
)

def _decode(value):
    if isinstance(value, bytes):
        return value.decode("utf-8", "replace")
    return str(value) if value is not None else ""

def _elf_cstr(data, off):
    if off < 0 or off >= len(data):
        return ""
    end = data.find(b"\x00", off)
    if end < 0:
        end = len(data)
    return data[off:end].decode("utf-8", "replace")

def parse_plt_got_funcs(elf_path):
    """Map ``.plt.got`` stub address -> external symbol name.

    Each stub is ``ff 25 <disp32>`` (``jmp *disp(%rip)``); the GOT slot
    address is ``entry_addr + 6 + disp32``.  Looking that slot up in
    ``.rela.dyn``/``.rela.plt`` and then in ``.dynsym`` yields the
    external name (e.g. ``0x2448 -> malloc`` in the O0 ``wc`` binary,
    whose stub lives in ``.plt.got`` rather than ``.plt``).
    Only ELF64 little-endian inputs are supported (the lab binaries
    are x86-64); anything else yields an empty map.
    """
    result = {}
    if not elf_path or not os.path.isfile(elf_path):
        return result
    try:
        with open(elf_path, "rb") as fh:
            elf = ELFFile(fh)
            if getattr(elf, "little_endian", True) is False:
                return result
            pltgot = elf.get_section_by_name(".plt.got")
            dynsym = elf.get_section_by_name(".dynsym")
            if pltgot is None or dynsym is None:
                return result
            plt_base = pltgot.header.sh_addr
            plt_data = pltgot.data()
            try:
                strsec = elf.get_section(dynsym.header.sh_link)
                strdata = strsec.data() if strsec is not None else b""
            except Exception:
                return result
            dyn_entsize = dynsym.header.sh_entsize or 24
            dyn_data = dynsym.data()
            dyn_count = len(dyn_data) // dyn_entsize if dyn_entsize else 0
            dyn_names = []
            for i in range(dyn_count):
                off = i * dyn_entsize
                st_name = int.from_bytes(dyn_data[off:off + 4], "little")
                dyn_names.append(_elf_cstr(strdata, st_name).split("@")[0])
            rel_by_offset = {}
            for sec_name in (".rela.dyn", ".rela.plt"):
                sec = elf.get_section_by_name(sec_name)
                if sec is None:
                    continue
                try:
                    rdata = sec.data()
                except Exception:
                    continue
                rentsize = sec.header.sh_entsize or 24
                if not rentsize:
                    continue
                for i in range(len(rdata) // rentsize):
                    off = i * rentsize
                    if off + 16 > len(rdata):
                        break
                    r_offset = int.from_bytes(rdata[off:off + 8], "little")
                    r_info = int.from_bytes(rdata[off + 8:off + 16], "little")
                    sym_idx = r_info >> 32
                    if sym_idx < len(dyn_names) and dyn_names[sym_idx]:
                        rel_by_offset.setdefault(r_offset, dyn_names[sym_idx])
            for off in range(0, len(plt_data) - 5):
                if plt_data[off] == 0xFF and plt_data[off + 1] == 0x25:
                    disp = int.from_bytes(
                        plt_data[off + 2:off + 6], "little", signed=True)
                    entry_addr = plt_base + off
                    got_addr = entry_addr + 6 + disp
                    name = rel_by_offset.get(got_addr)
                    if name:
                        result[entry_addr] = name
    except Exception:
        return {}
    return result

def _plt_got_candidate_paths(debug_path, stripped_explicit=None):
    """ELF files to try for ``.plt.got`` payloads, best first.

    An explicit stripped ELF wins.  Otherwise fall back to the bench
    layout (``debug-info/.../<prog>.debug`` next to
    ``binaries/.../<prog>``), the debug sibling without the ``.debug``
    suffix, and finally the debug ELF itself (works when the caller
    passes a non-keep-debug binary whose payloads are intact).
    """
    cands = []

    def _add(p):
        if p and p not in cands:
            cands.append(p)

    _add(stripped_explicit)
    if debug_path:
        p = os.path.abspath(debug_path)
        parts = p.split(os.sep)
        base = parts[-1][:-len(".debug")] if parts[-1].endswith(".debug") else parts[-1]
        if "debug-info" in parts:
            parts2 = list(parts)
            parts2[parts2.index("debug-info")] = "binaries"
            parts2[-1] = base
            _add(os.sep.join(parts2))
        if parts[-1].endswith(".debug"):
            _add(os.path.join(os.path.dirname(p), base))
        _add(p)
    return [c for c in cands if os.path.isfile(c)]

def parse_elf_debug(debug_elf_path, stripped_elf_path=None):
    """Parse bin.debug: sections, symtab (funcs/objects) and DWARF subs.

    ``debug_elf_path`` is the .debug ELF file (a directory containing
    ``bin.debug`` is also accepted).  Returns a plain dict (no live ELF
    handles) so callers can reuse it without holding files open:
      sections: [{name, addr, size, type}]
      funcs_by_addr: addr -> [ {name, size, bind, shndx} ... ]  (defined)
      funcs_by_name: name -> [ {addr, size, bind} ... ]
      objects: [ {name, addr, size, bind, section} ]            (defined OBJECT)
      dwarf_by_addr: addr -> {name, linkage_name, cu_file, cu_comp_dir,
                              cu_file_resolved, size}
      plt_got_funcs: addr -> external name for ``.plt.got`` stubs
                     (parsed from ``stripped_elf_path`` when given,
                     else from a heuristic sibling, else the debug ELF)
    """
    path = (os.path.join(debug_elf_path, "bin.debug")
            if os.path.isdir(debug_elf_path) else debug_elf_path)
    sections = []
    funcs_by_addr = {}
    funcs_by_name = {}
    objects = []
    dwarf_by_addr = {}
    with open(path, "rb") as fh:
        elf = ELFFile(fh)
        for sec in elf.iter_sections():
            sections.append(
                {
                    "name": sec.name,
                    "addr": sec.header.sh_addr,
                    "size": sec.header.sh_size,
                    "type": sec.header.sh_type,
                }
            )
        sec_names = {}
        for idx, sec in enumerate(elf.iter_sections()):
            sec_names[idx] = sec.name
        symtab = elf.get_section_by_name(".symtab")
        if symtab is not None:
            for sym in symtab.iter_symbols():
                st_type = sym["st_info"]["type"]
                if sym["st_shndx"] == "SHN_UNDEF":
                    continue
                addr = sym["st_value"]
                if addr == 0:
                    continue
                name = sym.name.split("@")[0]
                if not name:
                    continue
                entry = {
                    "name": name,
                    "addr": addr,
                    "size": sym["st_size"],
                    "bind": sym["st_info"]["bind"],
                    "shndx": sym["st_shndx"],
                    "section": sec_names.get(sym["st_shndx"], ""),
                }
                if st_type == "STT_FUNC":
                    funcs_by_addr.setdefault(addr, []).append(entry)
                    funcs_by_name.setdefault(name, []).append(entry)
                elif st_type == "STT_OBJECT":
                    objects.append(entry)
        # DWARF: compile units + subprograms with a low_pc.
        try:
            dwarf = elf.get_dwarf_info()
            for cu in dwarf.iter_CUs():
                top = cu.get_top_DIE()
                cu_attr = top.attributes.get("DW_AT_name")
                cu_file = _decode(cu_attr.value) if cu_attr else ""
                dir_attr = top.attributes.get("DW_AT_comp_dir")
                comp_dir = _decode(dir_attr.value) if dir_attr else ""
                if cu_file and not os.path.isabs(cu_file) and comp_dir:
                    resolved = os.path.normpath(os.path.join(comp_dir, cu_file))
                else:
                    resolved = cu_file
                for die in cu.iter_DIEs():
                    if die.tag != "DW_TAG_subprogram":
                        continue
                    if "DW_AT_low_pc" not in die.attributes:
                        continue
                    if "DW_AT_declaration" in die.attributes:
                        continue
                    low = die.attributes["DW_AT_low_pc"].value
                    size = 0
                    hp = die.attributes.get("DW_AT_high_pc")
                    if hp is not None:
                        # DW_FORM_addr gives an absolute end, DWARF5 offset
                        # forms give a length; handle both.
                        if hp.form in ("DW_FORM_addr",):
                            size = hp.value - low if hp.value > low else 0
                        else:
                            size = hp.value if hp.value <= 0x1000000 else max(
                                hp.value - low, 0
                            )
                    name_attr = die.attributes.get("DW_AT_name")
                    link_attr = die.attributes.get("DW_AT_linkage_name")
                    dwarf_by_addr[low] = {
                        "name": _decode(name_attr.value) if name_attr else "",
                        "linkage_name": _decode(link_attr.value)
                        if link_attr
                        else "",
                        "cu_file": cu_file,
                        "cu_comp_dir": comp_dir,
                        "cu_file_resolved": resolved,
                        "size": size,
                    }
        except Exception:
            # DWARF is an enrichment (CU/tu mapping); symtab alone still
            # yields a usable alignment with gt_bc_path = null.
            pass
    plt_got_funcs = {}
    for cand in _plt_got_candidate_paths(path, stripped_elf_path):
        plt_got_funcs = parse_plt_got_funcs(cand)
        if plt_got_funcs:
            break
    objects.sort(key=lambda o: o["addr"])
    return {
        "sections": sections,
        "funcs_by_addr": funcs_by_addr,
        "funcs_by_name": funcs_by_name,
        "objects": objects,
        "dwarf_by_addr": dwarf_by_addr,
        "plt_got_funcs": plt_got_funcs,
    }

def build_tu_index(manifest, manifest_path=None):
    """Index manifest TUs by every plausible source-path spelling.

    DWARF CU names come in two spellings in this build (absolute paths
    from depfiles, and build-relative paths such as ``src/version.c``),
    so we key by the raw string, the build-dir-resolved absolute path
    and the basename (basename only as a last resort).
    """
    build_dir = manifest.get("build_dir", "") or ""
    if build_dir and not os.path.isabs(build_dir) and manifest_path:
        build_dir = os.path.normpath(os.path.join(
            os.path.dirname(os.path.abspath(manifest_path)), build_dir))
    by_raw = {}
    by_abs = {}
    by_base = {}
    for tu in manifest.get("tus", []):
        src = tu.get("source", "")
        bc_abs = os.path.join(build_dir, tu.get("gt_bc", ""))
        by_raw.setdefault(src, []).append(tu)
        if src and not os.path.isabs(src):
            by_abs.setdefault(os.path.normpath(os.path.join(build_dir, src)), []).append(tu)
        by_base.setdefault(os.path.basename(src), []).append(tu)
    return {"build_dir": build_dir, "by_raw": by_raw, "by_abs": by_abs, "by_base": by_base}

def resolve_cu_to_bc(cu_file, cu_resolved, tu_index):
    """Return (gt_bc_abs, tu) for a DWARF CU file, or (None, None)."""
    candidates = []
    for key, table in (
        (cu_file, tu_index["by_raw"]),
        (cu_resolved, tu_index["by_abs"]),
        (cu_file, tu_index["by_abs"]),
        (cu_resolved, tu_index["by_raw"]),
    ):
        if key in table:
            candidates = table[key]
            break
    if not candidates:
        base = os.path.basename(cu_file or "")
        candidates = tu_index["by_base"].get(base, [])
        # Basename match is only trusted when unambiguous.
        if len(candidates) != 1:
            candidates = candidates[:1] if candidates else []
    if not candidates:
        return None, None
    tu = candidates[0]
    return os.path.join(tu_index["build_dir"], tu.get("gt_bc", "")), tu

def bc_defines(bc_path, llvm_dis=None):
    """Return {func_name: define_line} for a .bc via llvm-dis (cached)."""
    key = _bc_raw_cache_key(bc_path, llvm_dis)
    if key is None or not os.path.isfile(bc_path):
        return {}
    cached = _bc_define_cache.get(key)
    if cached is not None:
        return dict(cached)
    out = bc_disassembly(bc_path, llvm_dis=llvm_dis)
    if out is None:
        return {}
    result = {}
    for line in out.splitlines():
        if line.startswith("define "):
            m = _DEFINE_LINE_RE.search(line)
            if m:
                result[m.group(2)] = line
    _bc_define_cache.put(key, result)
    return dict(result)

def parse_lifted_defines(text):
    """Return [(lifted_name, line_no)] for every define in lifted.ll."""
    out = []
    for lineno, line in enumerate(text.splitlines(), 1):
        if line.startswith("define "):
            m = DEFINE_RE.match(line)
            if m:
                name = m.group(1) if m.group(1).startswith('"') is False else m.group(1).strip('"')
                if m.group(2):
                    name = m.group(2)
                out.append((name, lineno))
    return out

def _primary_func_entry(entries, dwarf_entry=None):
    """Pick the most authoritative symtab entry at an address."""
    if not entries:
        return None
    scored = []
    for e in entries:
        score = 0
        if e["bind"] == "STB_GLOBAL":
            score += 4
        if e["size"] > 0:
            score += 2
        if dwarf_entry and e["name"] == dwarf_entry.get("name"):
            score += 8
        if dwarf_entry and e["name"] == dwarf_entry.get("linkage_name"):
            score += 8
        scored.append((score, e))
    scored.sort(key=lambda p: -p[0])
    return scored[0][1]

# ---------------------------------------------------------------------------
# Alignment driver (manifest mode and single-bitcode mode)
# ---------------------------------------------------------------------------


def align_inputs(lifted_path, debug_elf_path, gt_manifest_path=None,
                 gt_bc_path=None, llvm_dis=None, manifest=None,
                 stripped_elf_path=None):
    """Align lifted defines to GT functions.

    Exactly one of ``gt_manifest_path`` / ``gt_bc_path`` must select a
    ground-truth source (``manifest`` may pass an already-parsed manifest
    dict instead of a path, together with ``gt_manifest_path`` used only
    to resolve a relative ``build_dir``).

    Returns the alignment dict (``matched`` / ``missing_in_lifted`` /
    ``extra_in_lifted`` / ``crt_skipped`` / counts / inputs).  Writes
    nothing.
    """
    if bool(gt_manifest_path or manifest) == bool(gt_bc_path):
        raise ValueError(
            "exactly one of gt_manifest_path/manifest or gt_bc_path is required")
    if manifest is None and gt_manifest_path:
        with open(gt_manifest_path) as fh:
            manifest = json.load(fh)
    manifest_dir = (os.path.dirname(os.path.abspath(gt_manifest_path))
                    if gt_manifest_path else None)
    tu_index = None
    single_bc = None
    if gt_bc_path:
        single_bc = os.path.abspath(gt_bc_path)
    else:
        tu_index = build_tu_index(manifest, manifest_path=gt_manifest_path)
    elf_info = parse_elf_debug(debug_elf_path,
                               stripped_elf_path=stripped_elf_path)
    with open(lifted_path) as fh:
        lifted_text = fh.read()
    lifted_defines = parse_lifted_defines(lifted_text)

    addr_map = {}
    all_addrs = set(elf_info["funcs_by_addr"]) | set(elf_info["dwarf_by_addr"])
    for addr in sorted(all_addrs):
        dwarf_entry = elf_info["dwarf_by_addr"].get(addr)
        primary = _primary_func_entry(elf_info["funcs_by_addr"].get(addr, []), dwarf_entry)
        if primary is None and dwarf_entry is None:
            continue
        name = primary["name"] if primary else dwarf_entry["name"]
        size = primary["size"] if primary and primary["size"] else (
            dwarf_entry["size"] if dwarf_entry else 0
        )
        cu_file = dwarf_entry["cu_file"] if dwarf_entry else ""
        cu_resolved = dwarf_entry["cu_file_resolved"] if dwarf_entry else ""
        gt_bc = single_bc
        if dwarf_entry and tu_index is not None:
            gt_bc, _tu = resolve_cu_to_bc(cu_file, cu_resolved, tu_index)
        addr_map[addr] = {
            "addr": addr,
            "name": name,
            "linkage_name": dwarf_entry["linkage_name"] if dwarf_entry else "",
            "size": size,
            "bind": primary["bind"] if primary else "",
            "cu_file": cu_resolved or cu_file,
            "gt_bc_path": gt_bc,
            "has_symtab": primary is not None,
            "has_dwarf": dwarf_entry is not None,
            "symtab_names": [e["name"] for e in elf_info["funcs_by_addr"].get(addr, [])],
        }
    # ``.plt.got`` stubs (e.g. malloc/free reached through the GOT) have
    # no symtab/DWARF entry in the keep-debug ELF; register them by
    # their external name so ``FUN_<plt_got_addr>`` callees resolve.
    # They are external thunks, never GT defines, so they are excluded
    # from the missing/non-GT accounting below.
    plt_got_funcs = elf_info.get("plt_got_funcs", {}) or {}
    for addr in sorted(plt_got_funcs):
        if addr in addr_map:
            continue
        addr_map[addr] = {
            "addr": addr,
            "name": plt_got_funcs[addr],
            "linkage_name": "",
            "size": 0,
            "bind": "STB_GLOBAL",
            "cu_file": "",
            "gt_bc_path": None,
            "has_symtab": False,
            "has_dwarf": False,
            "symtab_names": [],
            "plt_got": True,
        }

    def gt_define_for(entry):
        if not entry or not entry.get("gt_bc_path"):
            return None
        defines = bc_defines(entry["gt_bc_path"], llvm_dis=llvm_dis)
        for cand in (entry["name"], entry.get("linkage_name", "")):
            if cand and cand in defines:
                return cand
        for cand in entry.get("symtab_names", []):
            if cand in defines:
                return cand
        return None

    matched = []
    extra = []
    crt_skipped = []
    matched_addrs = set()
    lifted_addrs = set()

    for lifted_name, lineno in lifted_defines:
        entry = None
        addr = None
        reason = None
        if lifted_name.startswith("FUN_") and re.fullmatch(r"FUN_[0-9a-fA-F]+", lifted_name):
            addr = int(lifted_name[4:], 16)
            lifted_addrs.add(addr)
            entry = addr_map.get(addr)
            if entry is None:
                reason = f"no_symtab_or_dwarf_entry_at_{lifted_name}"
        else:
            cands = elf_info["funcs_by_name"].get(lifted_name, [])
            if not cands:
                reason = f"no_symtab_function_named_{lifted_name}"
            else:
                chosen = None
                for c in cands:
                    if addr_map.get(c["addr"]) and addr_map[c["addr"]].get("gt_bc_path"):
                        chosen = c
                        break
                if chosen is None:
                    chosen = cands[0]
                addr = chosen["addr"]
                lifted_addrs.add(addr)
                entry = addr_map.get(addr)

        entry_name = entry["name"] if entry else ""
        if lifted_name in CRT_NAMES or entry_name in CRT_NAMES:
            crt_skipped.append(
                {
                    "lifted_name": lifted_name,
                    "gt_name": entry_name or lifted_name,
                    "addr": f"0x{addr:x}" if addr is not None else None,
                    "reason": "crt_glue",
                }
            )
            continue

        gt_name = gt_define_for(entry) if entry else None
        if entry is None:
            extra.append(
                {
                    "lifted_name": lifted_name,
                    "line": lineno,
                    "addr": f"0x{addr:x}" if addr is not None else None,
                    "reason": reason or "unresolved",
                }
            )
        elif not entry.get("gt_bc_path"):
            extra.append(
                {
                    "lifted_name": lifted_name,
                    "line": lineno,
                    "addr": f"0x{addr:x}" if addr is not None else None,
                    "symtab_name": entry["name"],
                    "cu_file": entry["cu_file"],
                    "reason": "no_gt_bc_mapping",
                }
            )
        elif gt_name is None:
            extra.append(
                {
                    "lifted_name": lifted_name,
                    "line": lineno,
                    "addr": f"0x{addr:x}" if addr is not None else None,
                    "symtab_name": entry["name"],
                    "cu_file": entry["cu_file"],
                    "gt_bc_path": entry["gt_bc_path"],
                    "reason": "no_gt_define_in_bc (linker/PLT thunk or inlined-away copy)",
                }
            )
        else:
            matched_addrs.add(entry["addr"])
            matched.append(
                {
                    "lifted_name": lifted_name,
                    "gt_name": gt_name,
                    "gt_bc_path": entry["gt_bc_path"],
                    "addr": f"0x{entry['addr']:x}",
                    "size": entry["size"],
                    "cu_file": entry["cu_file"],
                    "symtab_name": entry["name"],
                }
            )

    crt_addrs = {a for a, e in addr_map.items() if e["name"] in CRT_NAMES}
    seen_crt = {c["addr"] for c in crt_skipped if c.get("addr")}
    for addr in sorted(crt_addrs):
        e = addr_map[addr]
        if f"0x{addr:x}" not in seen_crt:
            crt_skipped.append(
                {
                    "lifted_name": None,
                    "gt_name": e["name"],
                    "addr": f"0x{addr:x}",
                    "in_lifted": addr in lifted_addrs,
                    "reason": "crt_glue",
                }
            )

    missing = []
    non_gt = []
    for addr in sorted(addr_map):
        e = addr_map[addr]
        if e.get("plt_got"):
            continue
        if addr in matched_addrs or addr in crt_addrs:
            continue
        gt_name = gt_define_for(e)
        if gt_name is None:
            non_gt.append(
                {
                    "gt_name_candidate": e["name"],
                    "addr": f"0x{addr:x}",
                    "size": e["size"],
                    "cu_file": e["cu_file"],
                    "gt_bc_path": e["gt_bc_path"],
                    "reason": "no_gt_define_in_bc_or_no_bc_mapping",
                }
            )
            continue
        missing.append(
            {
                "gt_name": gt_name,
                "gt_bc_path": e["gt_bc_path"],
                "addr": f"0x{addr:x}",
                "size": e["size"],
                "cu_file": e["cu_file"],
                "symtab_name": e["name"],
            }
        )

    matched.sort(key=lambda m: int(m["addr"], 16))
    build_dir = ""
    if isinstance(manifest, dict):
        build_dir = manifest.get("build_dir", "") or ""
        if build_dir and not os.path.isabs(build_dir) and manifest_dir:
            build_dir = os.path.normpath(os.path.join(manifest_dir, build_dir))
    return {
        "build_dir": build_dir,
        "binary": manifest.get("binary", "") if isinstance(manifest, dict) else "",
        "counts": {
            "lifted_defines": len(lifted_defines),
            "matched": len(matched),
            "missing_in_lifted": len(missing),
            "extra_in_lifted": len(extra),
            "crt_skipped": len(crt_skipped),
            "non_gt_symtab_funcs": len(non_gt),
            "coverage_matched_over_matched_plus_missing": (
                round(len(matched) / (len(matched) + len(missing)), 4)
                if (len(matched) + len(missing))
                else None
            ),
        },
        "matched": matched,
        "missing_in_lifted": missing,
        "extra_in_lifted": extra,
        "crt_skipped": crt_skipped,
        "non_gt_symtab_funcs": non_gt,
        "plt_got_funcs": {f"0x{a:x}": n for a, n in sorted(plt_got_funcs.items())},
        "inputs": {
            "lifted": os.path.abspath(lifted_path),
            "debug_elf": os.path.abspath(debug_elf_path),
            "stripped_elf": (os.path.abspath(stripped_elf_path)
                             if stripped_elf_path else None),
            "gt_manifest": os.path.abspath(gt_manifest_path) if gt_manifest_path else None,
            "gt_bc": os.path.abspath(gt_bc_path) if gt_bc_path else None,
        },
    }


def main(argv=None):
    """Standalone CLI: write alignment.json for one binary."""
    ap = argparse.ArgumentParser(description="Align GT functions to lifted defines")
    ap.add_argument("--lifted", required=True)
    ap.add_argument("--debug-elf", required=True)
    ap.add_argument("--stripped-elf", default=None,
                    help="stripped ELF carrying .plt.got/.dynsym payloads "
                         "(default: heuristic sibling of --debug-elf)")
    group = ap.add_mutually_exclusive_group(required=True)
    group.add_argument("--gt-manifest")
    group.add_argument("--gt-bc")
    ap.add_argument("--out", required=True, help="output alignment.json path")
    ap.add_argument("--llvm-dis", default=None,
                    help="llvm-dis path (default: $LLVM_DIS or config default)")
    args = ap.parse_args(argv)
    result = align_inputs(
        args.lifted, args.debug_elf,
        gt_manifest_path=args.gt_manifest, gt_bc_path=args.gt_bc,
        llvm_dis=args.llvm_dis, stripped_elf_path=args.stripped_elf)
    with open(args.out, "w") as fh:
        json.dump(result, fh, indent=2)
        fh.write("\n")
    c = result["counts"]
    print(f"lifted={c['lifted_defines']} matched={c['matched']} "
          f"missing={c['missing_in_lifted']} extra={c['extra_in_lifted']} "
          f"crt_skipped={c['crt_skipped']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
