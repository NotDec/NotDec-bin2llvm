#!/usr/bin/env python3
"""One-step canonicalization of a GT/lifted function pair for Alive2.

Pipeline (integrating the pilot-proven base + v2 + v2b + v2c stages,
applied in-memory per pair):

* base -- extract the GT function (``llvm-extract --keep-const-init``
  + ``opt --strip-debug``), build the lifted single-function module
  with a GT-signature wrapper (symbolicating bare addresses, renaming
  ``@FUN_*`` callees, aligning callee signatures; levels A-D ladder);
* v2 -- textual strip of metadata/strict attributes on both sides,
  GT ``mem2reg``, ``.rodata``/``.data``/``.bss`` base+offset
  symbolization on the lifted side, caller-demanded return-width
  relaxation (GT projection wrapper), wrapper inlining;
* v2b -- internal-callee dead-parameter bidirectional projection,
  ``call void`` external-signature alignment, pointer lifting that
  eliminates ``inttoptr`` of traced pointers, ``opt instcombine,dce``;
* v2c -- ``llvm.memset/memcpy/memmove`` intrinsic alignment when only
  one side uses the libc form;
* v2d -- non-escaping stack-slot splitting and ``noreturn`` declaration
  synchronisation;
* v2e -- bounded same-module GT callee inlining: when tgt no longer
  calls a GT-only direct callee, inline GT's own unique, non-recursive,
  non-vararg, in-budget definition (depth 1) into the GT (src) module.

Every stage has a fallback ladder and every emitted module is checked
with LLVM `opt -passes=verify`; a pair that no ladder level can verify
is reported ``VERIFY_FAIL`` instead of being silently dropped.

Tool paths are module globals set from the verifier config via
:func:`configure_tools` (defaults: LLVM bin dir from
``$SEM_EQUIV_LLVM_BIN_DIR`` or the container default).
"""

import collections
import concurrent.futures
import functools
import hashlib
import json
import os
import re
import subprocess
import tempfile
import types

from elftools.elf.elffile import ELFFile

try:
    from . import align as align_mod
except Exception:  # pragma: no cover - direct-module import fallback
    import align as align_mod  # type: ignore

LLVM_BIN_DIR = os.environ.get(
    "SEM_EQUIV_LLVM_BIN_DIR", "/sn640/NotDec/llvm-22.1.0.obj/bin")
LLVM_EXTRACT = os.path.join(LLVM_BIN_DIR, "llvm-extract")
LLVM_DIS = os.path.join(LLVM_BIN_DIR, "llvm-dis")
OPT = os.path.join(LLVM_BIN_DIR, "opt")


def configure_tools(llvm_bin_dir=None):
    """Point LLVM_EXTRACT/LLVM_DIS/OPT (and align's llvm-dis) at a bin dir."""
    global LLVM_BIN_DIR, LLVM_EXTRACT, LLVM_DIS, OPT
    if llvm_bin_dir:
        LLVM_BIN_DIR = llvm_bin_dir
    LLVM_EXTRACT = os.path.join(LLVM_BIN_DIR, "llvm-extract")
    LLVM_DIS = os.path.join(LLVM_BIN_DIR, "llvm-dis")
    OPT = os.path.join(LLVM_BIN_DIR, "opt")
    try:
        align_mod.configure_tools(llvm_dis_path=LLVM_DIS)
    except Exception:
        pass
    return LLVM_BIN_DIR



# --- base stage: generic text helpers ---------------------------

SSA_RE = r'%("[^"]+"|[A-Za-z0-9_.$-]+)'

INT_TYPES = {"i1", "i8", "i16", "i32", "i64", "i128", "i256"}

FLOAT_TYPES = {"half", "bfloat", "float", "double", "fp128", "x86_fp80", "ppc_fp128"}

# SysV XMM argument slots carry the low 32/64 bits of the floating-point
# value; the lifter models those slots as integer registers.
_FLOAT_INT_WIDTH = {"float": 32, "double": 64}

CC_TOKENS = {
    "ccc", "fastcc", "coldcc", "tailcc", "swifterror", "ghccc", "x86_fastcallcc",
    "x86_stdcallcc", "x86_thiscallcc", "x86_vectorcallcc", "wasmcc", "spir_kernel",
    "spir_func", "intel_ocl_bicc", "x86_64_sysvcc", "x86_64_win64cc", "aarch64_vector_pcs",
    "msp430_intrcc", "avr_intrcc", "avr_builtin", "cc64", "preserve_mostcc",
    "preserve_allcc", "cxx_fast_tlscc", "webkit_jscc", "anyregcc", "msp430_builtin",
}

NON_TYPE_TOKENS = {
    "internal", "private", "weak", "weak_odr", "linkonce", "linkonce_odr",
    "available_externally", "common", "appending", "extern_weak", "external",
    "hidden", "protected", "unnamed_addr", "local_unnamed_addr", "dso_local",
    "dso_preemptable", "noundef", "nonnull", "noalias", "signext", "zeroext",
    "nocapture", "readonly", "writeonly", "readnone", "argmemonly",
    "inreg", "nest", "returned", "immarg", "swiftself", "swiftasync",
    "swifterror", "dereferenceable", "dereferenceable_or_null", "align",
    "allocsize", "range", "elementtype", "byval", "sret", "inalloca",
    "preallocated", "captures", "nocallback", "nest",
}

PARAM_ATTR_PREFIXES = (
    "noundef", "nonnull", "zeroext", "signext", "inreg", "nest", "returned",
    "nocapture", "captures(", "readonly", "writeonly", "immarg", "swiftself",
    "swiftasync", "swifterror", "noalias", "align", "dereferenceable(",
    "dereferenceable_or_null(", "byval(", "sret(", "inalloca(", "preallocated(",
    "elementtype(", "range(",
)

def split_top_level(s, sep=","):
    parts, depth_paren, depth_brack, depth_brace, depth_angle = [], 0, 0, 0, 0
    in_str = False
    cur = ""
    i = 0
    while i < len(s):
        ch = s[i]
        if in_str:
            cur += ch
            if ch == "\\" and i + 1 < len(s):
                cur += s[i + 1]
                i += 2
                continue
            if ch == '"':
                in_str = False
        elif ch == '"':
            in_str = True
            cur += ch
        elif ch == "(":
            depth_paren += 1
            cur += ch
        elif ch == ")":
            depth_paren -= 1
            cur += ch
        elif ch == "[":
            depth_brack += 1
            cur += ch
        elif ch == "]":
            depth_brack -= 1
            cur += ch
        elif ch == "{":
            depth_brace += 1
            cur += ch
        elif ch == "}":
            depth_brace -= 1
            cur += ch
        elif ch == "<":
            depth_angle += 1
            cur += ch
        elif ch == ">":
            depth_angle = max(depth_angle - 1, 0)
            cur += ch
        elif ch == sep and depth_paren == 0 and depth_brack == 0 and depth_brace == 0 and depth_angle == 0:
            parts.append(cur)
            cur = ""
        else:
            cur += ch
        i += 1
    if cur.strip() or s.strip():
        parts.append(cur)
    return [p.strip() for p in parts if p.strip() != "" or s.strip() == ""] if s.strip() else []

def split_ws_top(s):
    """Split on spaces that are not inside (), [], {}, <> or strings."""
    toks, cur = [], ""
    depth = {"(": 0, "[": 0, "{": 0, "<": 0}
    close = {")": "(", "]": "[", "}": "{", ">": "<"}
    in_str = False
    i = 0
    while i < len(s):
        ch = s[i]
        if in_str:
            cur += ch
            if ch == "\\" and i + 1 < len(s):
                cur += s[i + 1]
                i += 2
                continue
            if ch == '"':
                in_str = False
        elif ch == '"':
            in_str = True
            cur += ch
        elif ch in depth:
            depth[ch] += 1
            cur += ch
        elif ch in close:
            depth[close[ch]] = max(depth[close[ch]] - 1, 0)
            cur += ch
        elif ch.isspace() and all(v == 0 for v in depth.values()):
            if cur:
                toks.append(cur)
                cur = ""
        else:
            cur += ch
        i += 1
    if cur:
        toks.append(cur)
    return toks

def find_matching(s, start, open_ch="(", close_ch=")"):
    depth = 0
    in_str = False
    i = start
    while i < len(s):
        ch = s[i]
        if in_str:
            if ch == "\\":
                i += 2
                continue
            if ch == '"':
                in_str = False
        elif ch == '"':
            in_str = True
        elif ch == open_ch:
            depth += 1
        elif ch == close_ch:
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1

def extract_ret_type(prefix):
    """Last type token of a define/declare/call prefix (mods/attrs removed)."""
    toks = split_ws_top(prefix)
    types = []
    for t in toks:
        base = t.split("(", 1)[0]
        if t in CC_TOKENS or t in NON_TYPE_TOKENS or base in NON_TYPE_TOKENS:
            continue
        if t.startswith("#"):
            continue
        types.append(t)
    return types[-1] if types else "void"

def parse_param(raw):
    toks = split_ws_top(raw.strip())
    if not toks:
        return {"raw": raw, "type": "", "attrs": "", "name": ""}
    ptype = toks[0]
    rest = toks[1:]
    name = ""
    if rest and rest[-1].startswith("%"):
        name = rest[-1]
        rest = rest[:-1]
    return {"raw": raw.strip(), "type": ptype, "attrs": " ".join(rest), "name": name}

def parse_sig_line(line):
    """Parse a define/declare line into ret/cc/params/vararg."""
    m = re.search(r'@("(?:[^"]+)"|[A-Za-z0-9_.$-]+)\s*\(', line)
    if not m:
        return None
    name = m.group(1).strip('"')
    open_idx = line.index("(", m.start())
    close_idx = find_matching(line, open_idx)
    if close_idx < 0:
        return None
    prefix = line[: m.start()]
    # Drop leading define/declare keyword tokens for ret extraction.
    prefix = re.sub(r"^\s*(define|declare)\b", "", prefix)
    toks = split_ws_top(prefix)
    cc = None
    for t in toks:
        if t in CC_TOKENS:
            cc = t
            break
    ret = extract_ret_type(prefix)
    params_str = line[open_idx + 1 : close_idx]
    params = []
    vararg = False
    if params_str.strip():
        for part in split_top_level(params_str):
            if part.strip() == "...":
                vararg = True
            else:
                params.append(parse_param(part))
    return {
        "name": name,
        "ret": ret,
        "cc": cc,
        "params": params,
        "param_types": [p["type"] for p in params],
        "vararg": vararg,
        "raw_line": line.strip(),
    }

def is_aggregate_type(t):
    return (
        t.startswith("{")
        or t.startswith("<")
        or t.startswith("[")
        or t.startswith("%")
        or t in ("token", "metadata")
    )

def sig_complexity(gt_sig, lifted_sig):
    """Return a skip reason if this GT signature cannot be auto-adapted."""
    if gt_sig["vararg"]:
        return "vararg_gt_signature"
    for idx, p in enumerate(gt_sig["params"]):
        attrs = p["attrs"]
        for bad in ("byval", "sret", "inalloca", "preallocated"):
            if bad in attrs:
                return f"param{idx}_{bad}_attribute"
        if is_aggregate_type(p["type"]):
            return f"param{idx}_aggregate_type_{p['type']}"
        if p["type"] in FLOAT_TYPES:
            lifted_t = None
            if lifted_sig and idx < len(lifted_sig["param_types"]):
                lifted_t = lifted_sig["param_types"][idx]
            if lifted_t != p["type"] and not _float_param_bridgeable(
                    p["type"], lifted_t):
                return f"param{idx}_float_type_{p['type']}_lifted_{lifted_t}"
    if is_aggregate_type(gt_sig["ret"]):
        lifted_r = lifted_sig["ret"] if lifted_sig else None
        if lifted_r != gt_sig["ret"]:
            return f"return_aggregate_type_{gt_sig['ret']}"
    if gt_sig["ret"] in FLOAT_TYPES:
        lifted_r = lifted_sig["ret"] if lifted_sig else None
        if lifted_r != gt_sig["ret"]:
            return f"return_float_type_{gt_sig['ret']}_lifted_{lifted_r}"
    if gt_sig.get("cc") == "swifterror":
        return "swifterror_calling_convention"
    return None

def _float_lifted_positional_ok(gt_type, lp):
    """Same-position float compatibility when no SysV map applies."""
    lifted_t = lp["type"]
    if lifted_t == gt_type:
        return True
    if not _float_param_bridgeable(gt_type, lifted_t):
        return False
    # A named integer carrier must be a vector-register slot
    # (XMM/YMM/ZMM); anonymous/legacy params keep positional bridging.
    slot = _sysv_slot_from_param_name(lp.get("name"))
    if slot is None:
        return True
    return isinstance(slot, str) and slot.startswith("XMM")

def _float_lifted_sysv_ok(gt_type, lp):
    """Mapped SysV-slot float compatibility."""
    lifted_t = lp["type"]
    if lifted_t == gt_type:
        return True
    return _float_param_bridgeable(gt_type, lifted_t)

def sig_is_simple_for_callee(gt_sig, lifted_sig):
    """For a callee we may align fixed params; vararg callee is OK."""
    lifted_params = lifted_sig["params"] if lifted_sig else []
    # Bind by SysV slots when the lifted signature encodes them: this
    # lets omitted leading dead GT params shift the remaining ones
    # (``%XMM0.arg`` -> GT float index 1, ``%RSI.arg`` -> GT index 2).
    sysv_map = None
    if lifted_sig and lifted_params:
        sysv_map = _sysv_wrapper_arg_map(
            gt_sig["params"], lifted_params)
    for idx, p in enumerate(gt_sig["params"]):
        for bad in ("byval", "sret", "inalloca", "preallocated"):
            if bad in p["attrs"]:
                return False
        if is_aggregate_type(p["type"]):
            return False
        if p["type"] in FLOAT_TYPES:
            if not lifted_sig:
                return False
            if sysv_map is not None:
                lidx = None
                for i, gt_idx in enumerate(sysv_map):
                    if gt_idx == idx:
                        lidx = i
                        break
                if lidx is None or not _float_lifted_sysv_ok(
                        p["type"], lifted_params[lidx]):
                    return False
            else:
                if idx >= len(lifted_params):
                    return False
                if not _float_lifted_positional_ok(
                        p["type"], lifted_params[idx]):
                    return False
    if is_aggregate_type(gt_sig["ret"]):
        if not lifted_sig or lifted_sig["ret"] != gt_sig["ret"]:
            return False
    if gt_sig["ret"] in FLOAT_TYPES:
        if not lifted_sig or lifted_sig["ret"] != gt_sig["ret"]:
            return False
    return True

def int_bits(t):
    m = re.fullmatch(r"i(\d+)", t or "")
    return int(m.group(1)) if m else None

def _float_param_bridgeable(gt_type, lifted_type):
    """GT float/double parameter backed by a sufficiently wide int slot."""
    need = _FLOAT_INT_WIDTH.get(gt_type)
    width = int_bits(lifted_type)
    return need is not None and width is not None and width >= need

def conversion_op(src, dst, signext=False):
    """LLVM conversion mnemonic taking src-typed value to dst type, or None."""
    if src == dst:
        return None
    if dst == "ptr" and int_bits(src) is not None:
        return "inttoptr"
    if src == "ptr" and int_bits(dst) is not None:
        return "ptrtoint"
    sb, db = int_bits(src), int_bits(dst)
    if sb is not None and db is not None:
        if db > sb:
            return "sext" if signext else "zext"
        return "trunc"
    if src == "ptr" and dst == "ptr":
        return None
    # float/vector-ish fallbacks (complexity checks normally exclude these)
    if src in FLOAT_TYPES and dst in FLOAT_TYPES:
        return "fptrunc" if (FLOAT_TYPES.index(src) if False else False) else "bitcast"
    return "bitcast"

def conv_rhs(src, dst, expr, signext=False):
    op = conversion_op(src, dst, signext)
    if op is None:
        return None
    if op in ("trunc", "zext", "sext"):
        return f"{op} {src} {expr} to {dst}"
    if op in ("ptrtoint", "inttoptr"):
        return f"{op} {src} {expr} to {dst}"
    return f"bitcast {src} {expr} to {dst}"

def _indirect_types_compatible(lifted_t, gt_t):
    """SysV-ABI compatibility of a lifted type with a GT indirect-call
    type: identical, ``ptr`` <-> integer, or integer <-> integer of any
    width.  Floats must match exactly; aggregates never match here
    (the caller rejects them even when identical, so a bitcast
    fallback can never be emitted for an indirect call)."""
    if not lifted_t or not gt_t:
        return False
    if lifted_t == gt_t:
        return not is_aggregate_type(gt_t)
    if is_aggregate_type(lifted_t) or is_aggregate_type(gt_t):
        return False
    if lifted_t in FLOAT_TYPES or gt_t in FLOAT_TYPES:
        return False
    def _int_or_ptr(t):
        return t == "ptr" or int_bits(t) is not None
    return _int_or_ptr(lifted_t) and _int_or_ptr(gt_t)

# --- SysV AMD64 argument-register mapping for the GT wrapper -----------
# When the lifter drops leading dead GT parameters, the surviving lifted
# parameters keep their SysV register names (%RSI.arg, %RDX.arg, ...), so
# binding wrapper arguments by position (0, 1, ...) feeds the wrong GT
# argument (e.g. get_permissions: name/desc passed as mode/ctx).  Map by
# register slot instead: integer/pointer GT params take RDI, RSI, RDX,
# RCX, R8, R9 in order, float GT params take XMM0..XMM7, further params
# take stack slots in GT order.
SYSV_INT_REG_NAMES = ("RDI", "RSI", "RDX", "RCX", "R8", "R9")
SYSV_FLOAT_REG_NAMES = tuple(f"XMM{i}" for i in range(8))
_SYSV_REG_NAME_RE = re.compile(r"^(RDI|RSI|RDX|RCX|R8|R9)(?:\.|$)")
_SYSV_VEC_REG_NAME_RE = re.compile(r"^(?:XMM|YMM|ZMM)([0-7])(?:\.|$)")
_SYSV_STACK_PLUS_RE = re.compile(r"^stack\+(\d+)(?:\.|$)")
_SYSV_STACK_IDX_RE = re.compile(r"^stack_(\d+)(?:\.|$)")

def _sysv_param_class(ptype, name=None):
    """``int`` / ``float`` SysV argument class of a type, or None.

    A lifted vector-register slot (``XMM*`` / ``YMM*`` / ``ZMM*``)
    carrying a sufficiently wide integer payload is the floating-point
    argument class for SysV binding purposes.
    """
    if ptype in FLOAT_TYPES:
        return "float"
    if ptype == "ptr":
        return "int"
    if int_bits(ptype) is not None:
        if name and int_bits(ptype) in (32, 64, 128):
            slot = _sysv_slot_from_param_name(name)
            if isinstance(slot, str) and slot.startswith("XMM"):
                return "float"
        return "int"
    return None

def _sysv_slot_from_param_name(name):
    """Decode the SysV slot encoded in a lifted parameter name.

    Returns a register name (``RDI``..``R9``, ``XMM0``..``XMM7``;
    ``YMMn`` / ``ZMMn`` normalize to the aliased ``XMMn`` slot), a
    ``("stack", k)`` tuple (``stack+8`` is the first stack argument,
    i.e. ``stack_0``), or None when the name carries no slot.
    """
    if not name:
        return None
    bare = name[1:] if name.startswith("%") else name
    if len(bare) >= 2 and bare[0] == '"' and bare[-1] == '"':
        bare = bare[1:-1]
    m = _SYSV_STACK_PLUS_RE.match(bare)
    if m:
        off = int(m.group(1))
        if off >= 8 and off % 8 == 0:
            return ("stack", off // 8 - 1)
        return None
    m = _SYSV_STACK_IDX_RE.match(bare)
    if m:
        return ("stack", int(m.group(1)))
    m = _SYSV_REG_NAME_RE.match(bare.upper())
    if m:
        return m.group(1)
    m = _SYSV_VEC_REG_NAME_RE.match(bare.upper())
    if m:
        return f"XMM{m.group(1)}"
    return None

def _sysv_gt_slot_map(gt_params):
    """Map SysV slot -> GT parameter index, or None if unclassifiable."""
    slot_to_gt = {}
    stack_gts = []
    n_int = n_float = 0
    for idx, p in enumerate(gt_params):
        cls = _sysv_param_class(p["type"])
        if cls is None:
            return None
        if cls == "int":
            if n_int < len(SYSV_INT_REG_NAMES):
                slot_to_gt[SYSV_INT_REG_NAMES[n_int]] = idx
            else:
                stack_gts.append(idx)
            n_int += 1
        else:
            if n_float < len(SYSV_FLOAT_REG_NAMES):
                slot_to_gt[SYSV_FLOAT_REG_NAMES[n_float]] = idx
            else:
                stack_gts.append(idx)
            n_float += 1
    for k, idx in enumerate(stack_gts):
        slot_to_gt[("stack", k)] = idx
    return slot_to_gt

def _sysv_wrapper_arg_map(gt_params, lifted_params):
    """Per-lifted-parameter GT index by SysV register name, or None.

    All-or-nothing: every lifted parameter must decode to a distinct
    GT slot of the same argument class.  Any doubt (unrecognized name,
    duplicate slot, missing GT slot, class mismatch) returns None and
    the caller falls back to the original positional binding.
    """
    if not lifted_params:
        return None
    slot_to_gt = _sysv_gt_slot_map(gt_params)
    if slot_to_gt is None:
        return None
    result = []
    seen = set()
    for lp in lifted_params:
        slot = _sysv_slot_from_param_name(lp["name"])
        if slot is None or slot not in slot_to_gt:
            return None
        gt_idx = slot_to_gt[slot]
        if gt_idx in seen:
            return None
        gt_p = gt_params[gt_idx]
        gt_cls = _sysv_param_class(gt_p["type"])
        lp_cls = _sysv_param_class(lp["type"], lp["name"])
        if lp_cls != gt_cls:
            return None
        # A wide integer vector slot may stand for GT float/double only
        # when its width covers the floating-point type.
        if (gt_cls == "float" and lp["type"] != gt_p["type"]
                and not _float_param_bridgeable(gt_p["type"], lp["type"])):
            return None
        seen.add(gt_idx)
        result.append(gt_idx)
    return result

_LLVM_META_NAME_PAT = r'[-A-Za-z$_.][-A-Za-z0-9$_.]*'

def strip_notdec_metadata(line):
    new = re.sub(rf"!(?=notdec\.){_LLVM_META_NAME_PAT}\s*!\d+", "", line)
    return new

def strip_all_metadata(line):
    # Only used on lines where we drop every metadata attachment anyway
    # (canon modules carry no metadata section).  Removing a trailing
    # ", !name !N" attachment (phi incoming lists, stores) would leave a
    # dangling comma, so clean that up too.
    # LLVM metadata identifiers follow the general identifier syntax
    # ``[-a-zA-Z$._][-a-zA-Z$._0-9]*`` (hyphen, dollar and dot are legal).
    new = re.sub(rf"!{_LLVM_META_NAME_PAT}\s+!\d+", "", line)
    return re.sub(r"(?:\s*,\s*)+$", "", new.rstrip())

def strip_attr_groups(line):
    return re.sub(r"\s+#\d+\b", "", line)

def clean_decl_line(line):
    line = strip_notdec_metadata(line)
    line = strip_all_metadata(line)
    line = strip_attr_groups(line)
    return line.strip()


_VERIFY_OPT_FLAGS = ("-passes=verify", "-disable-output")
_VERIFY_CACHE = align_mod.BoundedCache(maxsize=4096)


class _VerifySubprocessFailure:
    """Wrapper for a verify subprocess exception (never cached)."""

    __slots__ = ("exc",)

    def __init__(self, exc):
        self.exc = exc


def _verify_subprocess_cached(text, flags=_VERIFY_OPT_FLAGS):
    """Run ``opt`` verify once per ``(sha256(text), flags, OPT)``.

    Returns ``(returncode, stderr, stdout)`` on a completed subprocess
    run, or a ``_VerifySubprocessFailure`` wrapper on timeout/exception.
    Only completed subprocess runs are cached; exceptions (including
    ``TimeoutExpired``) must retry on the next call.
    """
    digest = hashlib.sha256(
        text.encode("utf-8", "surrogatepass")).hexdigest()
    key = (digest, tuple(flags), OPT)

    def _compute():
        with tempfile.NamedTemporaryFile(
                "w", suffix="_v.ll", delete=False) as fh:
            fh.write(text)
            path = fh.name
        try:
            try:
                r = subprocess.run(
                    [OPT, *tuple(flags), path],
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                # Stabilize the ephemeral temp path so cached error
                # messages never point at a deleted file.
                stderr = (r.stderr or "").replace(path, "<verify.ll>")
                stdout = (r.stdout or "").replace(path, "<verify.ll>")
                return (r.returncode, stderr, stdout)
            except Exception as exc:  # pragma: no cover - timeout path
                return _VerifySubprocessFailure(exc)
        finally:
            try:
                os.unlink(path)
            except OSError:
                pass

    return _VERIFY_CACHE.get_or_compute(
        key, _compute,
        cacheable=lambda value: not isinstance(
            value, _VerifySubprocessFailure))


def verify_ir_text(text, tag):
    """Run LLVM22 opt -passes=verify on in-memory IR. Return (ok, msg)."""
    if not isinstance(text, str):
        with tempfile.NamedTemporaryFile("w", suffix=".ll", delete=False) as fh:
            fh.write(text)
            path = fh.name
        try:
            proc = subprocess.run(
                [OPT, "-passes=verify", "-disable-output", path],
                capture_output=True,
                text=True,
                timeout=120,
            )
            ok = proc.returncode == 0
            msg = (proc.stderr or proc.stdout or "").strip().splitlines()
            msg = " | ".join(msg[:3]) if msg else ""
            return ok, msg, proc.returncode
        except Exception as exc:  # pragma: no cover
            return False, str(exc), -1
        finally:
            try:
                os.unlink(path)
            except OSError:
                pass
    outcome = _verify_subprocess_cached(text)
    if isinstance(outcome, _VerifySubprocessFailure):
        return False, str(outcome.exc), -1
    returncode, stderr, stdout = outcome
    ok = returncode == 0
    msg = (stderr or stdout or "").strip().splitlines()
    msg = " | ".join(msg[:3]) if msg else ""
    return ok, msg, returncode

def _literal_for_type(t):
    """A constant literal of type ``t`` (for dropped void-call results)."""
    if t == "ptr":
        return "null"
    if int_bits(t) is not None:
        return "0"
    if t in ("float", "double"):
        return "0.0"
    return "zeroinitializer"

def _mask_ll_line(line, mask_identifiers=True):
    """Strip an LLVM ``;`` comment and mask quoted literal contents.

    Positions of non-comment characters are preserved and quote
    delimiters stay in place; the contents between quotes become
    spaces.  With ``mask_identifiers=False`` quoted identifiers directly
    following ``@`` or ``%`` are kept intact so callee/name extraction
    can still read them, while all other string literals are masked.
    """
    out = []
    in_str = False
    str_is_ident = False
    i = 0
    n = len(line)
    while i < n:
        ch = line[i]
        if in_str:
            if ch == "\\" and i + 1 < n:
                if str_is_ident and not mask_identifiers:
                    out.append(line[i:i + 2])
                else:
                    out.append("  ")
                i += 2
                continue
            if ch == '"':
                in_str = False
                out.append(ch)
                i += 1
                continue
            if str_is_ident and not mask_identifiers:
                out.append(ch)
            else:
                out.append(" ")
            i += 1
            continue
        if ch == ";":
            break
        if ch == '"':
            in_str = True
            prev = line[i - 1] if i > 0 else ""
            str_is_ident = prev in ("@", "%")
            out.append(ch)
            i += 1
            continue
        out.append(ch)
        i += 1
    return "".join(out)


_TEXT_MASK_CACHE = align_mod.BoundedCache(maxsize=512)
_TEXT_ATTR_GROUPS_CACHE = align_mod.BoundedCache(maxsize=1024)
_TEXT_EXPLICIT_NORETURN_CACHE = align_mod.BoundedCache(maxsize=1024)
_TEXT_INFER_NORETURN_CACHE = align_mod.BoundedCache(maxsize=512)


def _text_content_hash(text):
    """Full-text content hash used as the memoization key."""
    if text is None:
        text = ""
    return hashlib.sha256(
        text.encode("utf-8", "surrogatepass")).hexdigest()


@functools.lru_cache(maxsize=64)
def _attr_token_re(attr):
    return re.compile(
        r"(?<![A-Za-z0-9_.$-])" + re.escape(attr) + r"\b")


_ATTR_DEF_RE = re.compile(
    r"attributes\s+#(\d+)\s*=\s*\{([^}]*)\}")
_ATTR_GROUP_REF_RE = re.compile(r"#(\d+)\b")
_RET_RE = re.compile(r"^ret\b")
_UNREACHABLE_RE = re.compile(r"^unreachable\b")


def _mask_ll_text(text, mask_identifiers=True):
    """Apply :func:`_mask_ll_line` to every line of *text* (memoized)."""
    key = (_text_content_hash(text), bool(mask_identifiers))
    cached = _TEXT_MASK_CACHE.get(key)
    if cached is not None:
        return cached

    def _compute():
        return "\n".join(
            _mask_ll_line(line, mask_identifiers=mask_identifiers)
            for line in (text or "").splitlines())

    return _TEXT_MASK_CACHE.get_or_compute(key, _compute)


def _attr_groups_with(text, attr):
    """Attribute-group ids whose real definition contains token *attr*."""
    key = (_text_content_hash(text), attr)
    cached = _TEXT_ATTR_GROUPS_CACHE.get(key)
    if cached is not None:
        return set(cached)

    def _compute():
        groups = set()
        pat = _attr_token_re(attr)
        masked = _mask_ll_text(text)
        for m in _ATTR_DEF_RE.finditer(masked):
            if pat.search(m.group(2)):
                groups.add(m.group(1))
        return frozenset(groups)

    value = _TEXT_ATTR_GROUPS_CACHE.get_or_compute(key, _compute)
    return set(value)


def _noreturn_attr_groups(text):
    """Attribute-group numbers whose definition contains ``noreturn``."""
    return _attr_groups_with(text, "noreturn")


_NR_SSA_TOK = r'(?:%"(?:\\.|[^"\\])*"|%[^\s=]+)'
_NR_CALL_RE = re.compile(r'@("(?:[^"]+)"|[A-Za-z0-9_.$-]+)\s*\(')
_NR_LABEL_RE = re.compile(
    r'^(?:"(?:[^"]+)"|[-A-Za-z$._0-9]+):\s*(?:;.*)?$')
_NR_TARGET_RE = re.compile(
    r'\blabel\s+%("[^"]+"|[-A-Za-z$._0-9]+)')
_NR_CALL_INSTR_RE = re.compile(
    r'^(?:' + _NR_SSA_TOK + r'\s*=\s*)?'
    r'(?:tail\s+|musttail\s+|notail\s+)?call\b')
_NR_BAD_INSTR_RE = re.compile(
    r'^(?:' + _NR_SSA_TOK + r'\s*=\s*)?(?:invoke|resume|indirectbr|callbr|'
    r'cleanupret|catchret|catchswitch)\b')
_NR_ASM_RE = re.compile(r'(?<![@%A-Za-z0-9_.$-])asm\b')
_NR_CONDITIONAL_RETURN_FUNCS = frozenset({"error", "error_at_line"})
_NR_TERMINATORS = (
    "unreachable", "br", "switch", "ret", "resume", "indirectbr",
    "invoke", "callbr", "cleanupret", "catchret", "catchswitch",
)
_HEADER_KIND_RE = re.compile(r'^\s*(define|declare)\b')
_HEADER_AT_RE = re.compile(r'@(?:"[^"]*"|[A-Za-z0-9_.$-]+)\s*\(')
_NR_INVOKE_DEF_RE = re.compile(
    r'^(?:' + _NR_SSA_TOK + r'\s*=\s*)?(invoke|callbr)\b')
_NR_TERM_RES = {
    kw: re.compile(r'^' + kw + r'\b') for kw in _NR_TERMINATORS
}
_NR_BR_SWITCH_RE = re.compile(r"^(?:br|switch)\b")
_NR_CALL_HEAD_RE = re.compile(
    r'^(?:' + _NR_SSA_TOK + r'\s*=\s*)?'
    r'(?:tail\s+|musttail\s+|notail\s+)?call\b(.*)$')
_NR_CALLEE_TOKEN_RE = re.compile(
    r'^@(?:"([^"]*)"|([A-Za-z0-9_.$-]+))\s*\(')


def _header_parts(line):
    """Return ``(core, masked, kind, attr_suffix)`` for a header line.

    ``core`` has comments stripped, ``masked`` additionally masks all
    quoted contents, and ``attr_suffix`` is the masked text after the
    parameter list (where function attributes live).  Non-header lines
    yield ``kind=None`` / ``attr_suffix=None``.
    """
    core = strip_comment(line)
    masked = _mask_ll_line(core, mask_identifiers=True)
    km = _HEADER_KIND_RE.match(masked)
    kind = km.group(1) if km else None
    suffix = None
    if kind is not None:
        nm = _HEADER_AT_RE.search(masked)
        if nm:
            open_idx = masked.index("(", nm.start())
            close_idx = find_matching(masked, open_idx)
            if close_idx >= 0:
                suffix = masked[close_idx + 1:]
    return core, masked, kind, suffix


def _suffix_has_attr(suffix, attr, group_ids=()):
    """True when real attribute text contains *attr* or a matching group."""
    if suffix is None:
        return False
    pat = _attr_token_re(attr)
    if pat.search(suffix):
        return True
    if group_ids:
        refs = set(_ATTR_GROUP_REF_RE.findall(suffix))
        if refs & set(group_ids):
            return True
    return False


def _header_has_attr(line, attr, group_ids=()):
    """Token-accurate, comment/string-aware header attribute check."""
    _core, _masked, kind, suffix = _header_parts(line)
    if kind is None:
        return False
    return _suffix_has_attr(suffix, attr, group_ids)


def _explicit_noreturn_names(text, kinds=("define", "declare")):
    """Names explicitly marked ``noreturn`` on define/declare headers.

    Only real header attributes (literal token or a referenced attribute
    group whose sanitized definition contains ``noreturn``) count.
    Comments, quoted string contents and call/invoke lines are ignored.
    """
    kinds = tuple(kinds)
    key = (_text_content_hash(text), kinds)
    cached = _TEXT_EXPLICIT_NORETURN_CACHE.get(key)
    if cached is not None:
        return set(cached)

    def _compute():
        names = set()
        groups = _noreturn_attr_groups(text)
        for line in (text or "").splitlines():
            core, _masked, kind, suffix = _header_parts(line)
            if kind is None or kind not in kinds or suffix is None:
                continue
            if _suffix_has_attr(suffix, "noreturn", groups):
                sig = parse_sig_line(core)
                if sig:
                    names.add(sig["name"])
        return frozenset(names)

    value = _TEXT_EXPLICIT_NORETURN_CACHE.get_or_compute(key, _compute)
    return set(value)


def _llvm_define_bodies(text):
    """Map defined function name -> [(header, body_lines), ...]."""
    defs = {}
    lines = (text or "").splitlines()
    i = 0
    n = len(lines)
    while i < n:
        line = lines[i]
        if line.startswith("define "):
            sig = parse_sig_line(line)
            body = []
            j = i + 1
            while j < n and lines[j].strip() != "}":
                body.append(lines[j])
                j += 1
            if sig:
                defs.setdefault(sig["name"], []).append((line, body))
            i = j + 1
        else:
            i += 1
    return defs


def _llvm_bracket_delta(line):
    """Net ``[]`` bracket delta outside quoted LLVM string literals."""
    delta = 0
    in_str = False
    i = 0
    while i < len(line):
        ch = line[i]
        if in_str:
            if ch == "\\":
                i += 2
                continue
            if ch == '"':
                in_str = False
        elif ch == '"':
            in_str = True
        elif ch == "[":
            delta += 1
        elif ch == "]":
            delta -= 1
        i += 1
    return delta


def _llvm_function_blocks(body_lines):
    """Split a define body into [{"label": str|None, "instrs": [str]}].

    Returns ``None`` when the body cannot be split conservatively (e.g.
    an unbalanced multi-line instruction).
    """
    blocks = []
    cur = {"label": None, "instrs": []}
    cur_added = False
    pending = []
    depth = 0

    def flush():
        nonlocal cur_added, pending, depth
        if not pending:
            return
        instr = " ".join(pending).strip()
        pending = []
        depth = 0
        if not instr:
            return
        if not cur_added:
            blocks.append(cur)
            cur_added = True
        cur["instrs"].append(instr)

    for raw in body_lines:
        line = strip_comment(raw).strip()
        if not line or line.startswith("#dbg_"):
            continue
        if depth == 0 and _NR_LABEL_RE.match(line):
            if pending:
                return None
            label = line[:-1].strip() if line.endswith(":") else line
            if label.startswith('"') and label.endswith('"'):
                label = label[1:-1]
            cur = {"label": label, "instrs": []}
            cur_added = True
            blocks.append(cur)
            continue
        pending.append(line)
        depth += _llvm_bracket_delta(line)
        if depth < 0:
            return None
        if depth == 0:
            flush()
    if pending or depth != 0:
        return None
    return blocks


def _noreturn_terminator_kind(instr):
    s = _mask_ll_line(instr, mask_identifiers=False).lstrip()
    m = _NR_INVOKE_DEF_RE.match(s)
    if m:
        return m.group(1)
    for kw in _NR_TERMINATORS:
        if _NR_TERM_RES[kw].match(s):
            return kw
    return None


def _branch_successors(instr):
    s = _mask_ll_line(instr, mask_identifiers=False).lstrip()
    if not _NR_BR_SWITCH_RE.match(s):
        return []
    out = []
    for tok in _NR_TARGET_RE.findall(s):
        name = tok.strip('"')
        if name not in out:
            out.append(name)
    return out


def _call_callee_name(instr):
    """Return the direct callee name of a ``call`` instruction or None.

    Only the actual callee operand position is accepted: comments and
    string literals are masked first, inline-asm keywords/indirect
    callees are rejected, and argument values are never searched.
    """
    text = _mask_ll_line(instr, mask_identifiers=False).strip()
    if not _NR_CALL_INSTR_RE.match(text):
        return None
    if _NR_ASM_RE.search(_mask_ll_line(instr, mask_identifiers=True)):
        return None
    m = _NR_CALL_HEAD_RE.match(text)
    if not m:
        return None
    for tok in split_ws_top(m.group(1).strip()):
        if tok.startswith("@"):
            cm = _NR_CALLEE_TOKEN_RE.match(tok)
            if not cm:
                return None
            return cm.group(1) if cm.group(1) is not None else cm.group(2)
        if tok.startswith("%") and "(" in tok:
            return None
    return None


def _blocks_direct_callees(blocks):
    """Direct callee names called from parsed function blocks."""
    out = set()
    for blk in blocks or ():
        for ins in blk["instrs"]:
            if not _NR_CALL_INSTR_RE.match(
                    _mask_ll_line(ins, mask_identifiers=False).strip()):
                continue
            callee = _call_callee_name(ins)
            if callee:
                out.add(callee)
    return out


def _body_has_real_ret(body_lines):
    """True when the body contains a real ``ret`` instruction."""
    for raw in body_lines:
        scan = _mask_ll_line(raw, mask_identifiers=True).strip()
        if not scan or scan.startswith("#dbg_"):
            continue
        if _NR_LABEL_RE.match(scan):
            continue
        if _RET_RE.match(scan):
            return True
    return False


def _noreturn_body_proven(body_lines, known_noreturn, header="",
                          naked_group_ids=(), _blocks=None):
    """Conservatively prove a GT function body cannot return normally.

    Rules (all must hold):
    * the definition is not marked ``naked`` (literal or real group);
    * the body contains no inline ``asm`` instruction;
    * no ``ret``/``resume``/``invoke``/``indirectbr``/``callbr``/exception
      terminators anywhere in the body;
    * every block is well formed and ends in a terminator;
    * every reachable path from entry ends either in ``unreachable`` or
      in a call to a member of ``known_noreturn`` (an unconditional
      proven-noreturn call makes the rest of its block dead);
    * the reachable non-sink CFG is acyclic (no reachable back-edge loop
      that can bypass an ``unreachable``/noreturn sink).
    """
    if header and _header_has_attr(header, "naked", naked_group_ids):
        return False
    for raw in body_lines:
        s = _mask_ll_line(raw, mask_identifiers=True).strip()
        if not s or s.startswith("#dbg_"):
            continue
        if _NR_LABEL_RE.match(s):
            continue
        if _RET_RE.match(s):
            return False
        if _NR_BAD_INSTR_RE.match(s):
            return False
        if _NR_ASM_RE.search(s):
            return False
    blocks = (_blocks if _blocks is not None
              else _llvm_function_blocks(body_lines))
    if not blocks:
        return False
    label_to_idx = {}
    for idx, blk in enumerate(blocks):
        lbl = blk["label"]
        if lbl is not None:
            if lbl in label_to_idx:
                return False
            label_to_idx[lbl] = idx
        if not blk["instrs"]:
            return False
    sinks = set()
    edges = {}
    for idx, blk in enumerate(blocks):
        instrs = blk["instrs"]
        for k, ins in enumerate(instrs):
            if _NR_BAD_INSTR_RE.match(
                    _mask_ll_line(ins, mask_identifiers=False).strip()):
                return False
            if _NR_ASM_RE.search(
                    _mask_ll_line(ins, mask_identifiers=True)):
                return False
            term = _noreturn_terminator_kind(ins)
            if term is not None and k != len(instrs) - 1:
                return False
        last = instrs[-1]
        term = _noreturn_terminator_kind(last)
        if term is None:
            return False
        if term not in ("unreachable", "br", "switch"):
            return False
        sink = term == "unreachable"
        if not sink:
            for ins in instrs:
                if not _NR_CALL_INSTR_RE.match(
                        _mask_ll_line(ins, mask_identifiers=False).strip()):
                    continue
                callee = _call_callee_name(ins)
                if callee and callee in known_noreturn:
                    sink = True
                    break
        if sink:
            sinks.add(idx)
            continue
        succs = _branch_successors(last)
        if not succs:
            return False
        for name in succs:
            if name not in label_to_idx:
                return False
        edges[idx] = [label_to_idx[name] for name in succs]

    reachable = set()
    stack = [0]
    while stack:
        idx = stack.pop()
        if idx in reachable:
            continue
        reachable.add(idx)
        stack.extend(edges.get(idx, []))
    if not (reachable & sinks):
        return False
    non_sink = [i for i in reachable if i not in sinks]
    indeg = {i: 0 for i in non_sink}
    for i in non_sink:
        for j in edges.get(i, []):
            if j in sinks:
                continue
            if j not in indeg:
                return False
            indeg[j] += 1
    queue = [i for i, d in indeg.items() if d == 0]
    processed = 0
    while queue:
        i = queue.pop()
        processed += 1
        for j in edges.get(i, []):
            if j in sinks:
                continue
            indeg[j] -= 1
            if indeg[j] == 0:
                queue.append(j)
    if processed != len(non_sink):
        return False
    can_reach_sink = set(reachable & sinks)
    changed = True
    while changed:
        changed = False
        for i in non_sink:
            if i in can_reach_sink:
                continue
            if any(j in can_reach_sink for j in edges.get(i, [])):
                can_reach_sink.add(i)
                changed = True
    return reachable <= can_reach_sink


def _infer_noreturn_defines_uncached(text):
    """Defined names proven noreturn by real header attrs or body proof.

    Uses a reverse-call worklist: when a definition becomes proven only
    its direct callers are queued for re-evaluation instead of rescanning
    every definition per fixed-point round.
    """
    defs = _llvm_define_bodies(text)
    if not defs:
        return set()
    naked_groups = _attr_groups_with(text, "naked")
    explicit_decl = _explicit_noreturn_names(text, kinds=("declare",))
    explicit_def = _explicit_noreturn_names(text, kinds=("define",))
    single = {name: entries[0] for name, entries in defs.items()
              if len(entries) == 1}
    known = set(explicit_decl)
    proven = set()
    for name, (_header, body) in single.items():
        # A real define-header noreturn attribute is trusted, but never
        # for a definition whose body still contains a real ``ret``.
        if name in explicit_def and not _body_has_real_ret(body):
            proven.add(name)
            known.add(name)
    blocks_map = {}
    rev_deps = collections.defaultdict(set)
    for name, (_header, body) in single.items():
        blocks = _llvm_function_blocks(body)
        blocks_map[name] = blocks
        for callee in _blocks_direct_callees(blocks):
            rev_deps[callee].add(name)
    work = collections.deque()
    queued = set()
    for name in single:
        if name not in proven:
            work.append(name)
            queued.add(name)
    while work:
        name = work.popleft()
        queued.discard(name)
        if name in proven:
            continue
        header, body = single[name]
        if _noreturn_body_proven(
                body, known, header=header,
                naked_group_ids=naked_groups,
                _blocks=blocks_map.get(name)):
            proven.add(name)
            known.add(name)
            for caller in rev_deps.get(name, ()):
                if caller not in proven and caller not in queued:
                    work.append(caller)
                    queued.add(caller)
    return proven


def _infer_noreturn_defines(text):
    """Memoized wrapper around :func:`_infer_noreturn_defines_uncached`."""
    key = (_text_content_hash(text),)
    cached = _TEXT_INFER_NORETURN_CACHE.get(key)
    if cached is not None:
        return set(cached)

    def _compute():
        return frozenset(_infer_noreturn_defines_uncached(text))

    value = _TEXT_INFER_NORETURN_CACHE.get_or_compute(key, _compute)
    return set(value)


@functools.lru_cache(maxsize=8)
def _detect_gt_noreturn_cached(text):
    """Cached implementation of :meth:`CanonContext._detect_gt_noreturn`."""
    names = set(_explicit_noreturn_names(text, kinds=("declare",)))
    names |= _infer_noreturn_defines(text)
    defined_names = set(_llvm_define_bodies(text).keys())
    lines = (text or "").splitlines()
    for i, line in enumerate(lines):
        callee = _call_callee_name(line)
        if not callee:
            continue
        # GNU error/error_at_line return normally when status == 0, so
        # one call followed by unreachable never proves them noreturn.
        if callee in _NR_CONDITIONAL_RETURN_FUNCS:
            continue
        # Definitions are judged only by the real define/body proof.
        if callee in defined_names:
            continue
        for nxt in lines[i + 1:]:
            ns = _mask_ll_line(nxt, mask_identifiers=True).strip()
            if not ns or ns.startswith("#dbg_"):
                continue
            if _UNREACHABLE_RE.match(ns):
                names.add(callee)
            break
    return frozenset(names)


_BC_NORETURN_CACHE = align_mod.BoundedCache(maxsize=512)

def _bc_noreturn_defines(bc_path):
    """Function names defined ``noreturn`` in a GT bitcode file.

    Includes explicit ``noreturn`` attributes plus conservative
    fixed-point body proofs for internal GT definitions (cached per
    bitcode path).
    """
    if not bc_path:
        return set()
    key = align_mod._bc_raw_cache_key(bc_path, LLVM_DIS)
    if key is None:
        return set()
    cached = _BC_NORETURN_CACHE.get(key)
    if cached is not None:
        return set(cached)

    def _compute():
        out = align_mod.bc_disassembly(bc_path, LLVM_DIS, timeout=300)
        if out is None:
            return None
        return frozenset(_infer_noreturn_defines(out))

    value = _BC_NORETURN_CACHE.get_or_compute(
        key, _compute, cacheable=lambda v: v is not None)
    if value is None:
        return set()
    return set(value)

def decode_llvm_string(s):
    """Decode the inside of an LLVM c\"...\" literal to bytes."""
    out = bytearray()
    i = 0
    while i < len(s):
        ch = s[i]
        if ch == "\\" and i + 1 < len(s):
            nxt = s[i + 1]
            if nxt in "0123456789ABCDEFabcdef" and i + 2 < len(s) and all(
                c in "0123456789ABCDEFabcdef" for c in s[i + 1 : i + 3]
            ):
                out.append(int(s[i + 1 : i + 3], 16))
                i += 3
                continue
            if nxt == "\\":
                out.append(0x5C)
            elif nxt == '"':
                out.append(0x22)
            else:
                out.extend(nxt.encode("utf-8", "ignore"))
            i += 2
            continue
        out.extend(ch.encode("utf-8", "ignore"))
        i += 1
    return bytes(out)

def encode_llvm_string(data):
    out = []
    for b in data:
        if b == 0x22:
            out.append("\\22")
        elif b == 0x5C:
            out.append("\\5C")
        elif 0x20 <= b < 0x7F:
            out.append(chr(b))
        else:
            out.append(f"\\{b:02X}")
    return "".join(out)

# ---------------------------------------------------------------------------
# RELRO GOT external-function-pointer slots
# ---------------------------------------------------------------------------

R_X86_64_GLOB_DAT = 6


def parse_relro_got_function_slots(elf_path):
    """Map read-only RELRO ``.got`` slots to external function names.

    A slot is returned only when *all* of the following hold, which is
    what makes folding a load from it to ``@sym`` sound:

    * a ``PT_GNU_RELRO`` segment covers the slot's virtual address
      (after relocation the loader maps it read-only; the program
      itself can never overwrite it);
    * the slot lies in the ``.got`` section (not the lazy ``.got.plt``);
    * exactly one ``R_X86_64_GLOB_DAT`` relocation targets it;
    * the relocation's dynamic symbol is an *undefined* ``STT_FUNC``.

    Data-object slots (``stdout``/``stderr``/``optind``/``optarg`` are
    ``STT_OBJECT``) and any non-RELRO/writable slot are deliberately
    excluded.  Only ELF64 little-endian inputs are considered.
    """
    result = {}
    if not elf_path or not os.path.isfile(elf_path):
        return result
    try:
        with open(elf_path, "rb") as fh:
            elf = ELFFile(fh)
            if getattr(elf, "little_endian", True) is False:
                return result
            if getattr(elf, "elfclass", 64) != 64:
                return result
            relro = [
                (int(seg["p_vaddr"]), int(seg["p_vaddr"]) + int(seg["p_memsz"]))
                for seg in elf.iter_segments()
                if seg["p_type"] == "PT_GNU_RELRO"
            ]
            got = elf.get_section_by_name(".got")
            dynsym = elf.get_section_by_name(".dynsym")
            if not relro or got is None or dynsym is None:
                return result
            got_lo = int(got.header.sh_addr)
            got_hi = got_lo + int(got.header.sh_size)
            if got_hi <= got_lo:
                return result

            def _in_relro(addr):
                return any(lo <= addr < hi for lo, hi in relro)

            hits = collections.defaultdict(set)
            for sec_name in (".rela.dyn", ".rela.plt"):
                sec = elf.get_section_by_name(sec_name)
                if sec is None or sec.header.sh_type not in ("SHT_RELA", "SHT_REL"):
                    continue
                try:
                    rels = list(sec.iter_relocations())
                except Exception:
                    continue
                for rel in rels:
                    if int(rel["r_info_type"]) != R_X86_64_GLOB_DAT:
                        continue
                    addr = int(rel["r_offset"])
                    if not (got_lo <= addr < got_hi) or not _in_relro(addr):
                        continue
                    try:
                        sym = dynsym.get_symbol(int(rel["r_info_sym"]))
                    except Exception:
                        continue
                    if sym is None:
                        continue
                    if sym["st_info"]["type"] != "STT_FUNC":
                        continue
                    # An external import only: a defined STT_FUNC here
                    # would be a local symbol, not a GOT-resolved import.
                    if sym["st_shndx"] != "SHN_UNDEF":
                        continue
                    name = (sym.name or "").split("@")[0]
                    if name:
                        hits[addr].add(name)
            for addr, names in hits.items():
                if len(names) == 1:
                    result[addr] = next(iter(names))
    except Exception:
        return {}
    return result


def _module_function_decl(gt_text, name):
    """Clean ``declare`` line for ``@name`` from the GT module, or None.

    Serving as the soundness gate for RELRO folding: the symbol must be
    a function declared/defined in the source module (never a data
    object), and the same declaration is reused for the lifted module.
    """
    if not name or not gt_text:
        return None
    for line in gt_text.splitlines():
        s = line.strip()
        if not s.startswith(("declare ", "define ")):
            continue
        sig = parse_sig_line(line)
        if not sig or sig["name"] != name:
            continue
        h = cv2.parse_header(line)
        if h is None:
            continue
        new_h = dict(h)
        new_h["kind"] = "declare"
        return cv2.format_header(new_h)
    return None


RELRO_GOT_LOAD_RE = re.compile(
    r'^(\s*)(%(?:"[^"]+"|[A-Za-z0-9_.$-]+))\s*=\s*load\s+(i64|ptr)\s*,\s*ptr\s+'
    r'inttoptr\s*\(\s*i64\s+(\d+)\s+to\s+ptr\s*\)\s*(?:,[^;]*)?$')


def fold_relro_got_function_loads(li_text, gt_text, slots):
    """Fold RELRO GOT function-pointer loads into ``@sym`` references.

    .. note::
        C++ ``NativeFunctionPointerPromotion`` now folds RELRO GOT
        external-function loads natively (``P0-T2``); this helper is
        kept for backwards compatibility with older lifted ``.ll``
        artifacts that still contain the raw ``load i64, ptr inttoptr
        (i64 slot to ptr)`` form.

    ``slots`` maps a GOT slot virtual address (from
    :func:`parse_relro_got_function_slots`) to an external function
    name.  A load ``%v = load i64, ptr inttoptr (i64 A to ptr)`` for a
    known slot ``A`` becomes ``%v = ptrtoint ptr @sym to i64`` (or a
    ``ptr``-typed no-op GEP for the already pointer-lifted ``load ptr``
    form).  The declaration is added from the GT module when missing.

    No other load is touched: an unknown address, a writable/non-RELRO
    slot (absent from ``slots``), or a symbol without a function
    declaration in the GT module leaves the load unchanged.
    """
    stats = collections.Counter()
    if not slots or not li_text:
        return li_text, dict(stats)
    out = []
    used = []  # (addr, name, decl_line)
    for line in li_text.splitlines():
        m = RELRO_GOT_LOAD_RE.match(line)
        if not m:
            out.append(line)
            continue
        indent, res, load_ty, addr_text = m.groups()
        addr = int(addr_text)
        name = slots.get(addr)
        decl = _module_function_decl(gt_text, name) if name else None
        if not decl:
            out.append(line)
            continue
        quoted = quote_name(name)
        if load_ty == "i64":
            out.append(f"{indent}{res} = ptrtoint ptr {quoted} to i64")
        else:
            out.append(f"{indent}{res} = getelementptr i8, ptr {quoted}, i64 0")
        used.append((addr, name, decl))
        stats["relro_got_fnptr_folded"] += 1
    text = "\n".join(out)
    if not used:
        return text, dict(stats)

    # Add the GT-compatible declaration unless the lifted module
    # already mentions the symbol at all (a differently-typed
    # declaration is legal in LLVM for opaque function pointers).
    existing = set()
    for line in text.splitlines():
        s = line.strip()
        if s.startswith(("declare ", "define ")):
            sig = parse_sig_line(line)
            if sig:
                existing.add(sig["name"])
        elif s.startswith("@"):
            mm = re.match(r'@("?)([A-Za-z0-9_.$-]+)\1\s*=', s)
            if mm:
                existing.add(mm.group(2))
    add = []
    for _addr, name, decl in used:
        if name in existing:
            continue
        existing.add(name)
        add.append(decl)
    if add:
        lines = text.splitlines()
        insert_at = None
        for i, line in enumerate(lines):
            if line.startswith("declare "):
                insert_at = i + 1
        if insert_at is None:
            for i, line in enumerate(lines):
                if line.startswith("define "):
                    insert_at = i
                    break
        if insert_at is None:
            insert_at = len(lines)
        lines[insert_at:insert_at] = add + [""]
        text = "\n".join(lines)
        stats["relro_got_fnptr_decls_added"] += len(add)
    return text, dict(stats)


# ---------------------------------------------------------------------------
# Read-only constant function-pointer global load folding
# ---------------------------------------------------------------------------

_SYM_TOKEN_PAT = r'@(?:"(?:\\.|[^"])+"|[A-Za-z0-9_.$-]+)'
_SSA_TOKEN_PAT = r'%(?:"(?:\\.|[^"])+"|[A-Za-z0-9_.$-]+)'

_CONST_FNPTR_GLOBAL_RE = re.compile(
    r'^(' + _SYM_TOKEN_PAT + r')\s*=\s*(.*)$')
_CONST_FNPTR_LOAD_RE = re.compile(
    r'^(\s*)(' + _SSA_TOKEN_PAT + r')\s*=\s*'
    r'load\s+ptr\s*,\s*ptr\s+(' + _SYM_TOKEN_PAT + r')'
    r'(?:\s*,[^;]*)?\s*$')
_SSA_OR_STRING_RE = re.compile(
    r'%(?:"(?:\\.|[^"])+"|[A-Za-z0-9_.$-]+)|"(?:\\.|[^"])*"')
_WRITE_OP_RE = re.compile(r'\b(?:store|atomicrmw|cmpxchg)\b')
_ADDRSPACE_RE = re.compile(r'^addrspace\((\d+)\)$')

_CONST_FNPTR_FORBIDDEN_LINKAGE = {
    "weak", "weak_odr", "linkonce", "linkonce_odr", "common",
    "extern_weak", "available_externally", "appending",
    "externally_initialized", "external",
}
_CONST_FNPTR_ALLOWED_QUALIFIERS = {
    "internal", "private", "hidden", "protected", "default",
    "dso_local", "unnamed_addr", "local_unnamed_addr",
    "addrspace(0)",
}


def _const_fnptr_norm_sym(tok):
    if not tok or not tok.startswith("@"):
        return None
    return tok[1:].strip('"')


def _const_fnptr_has_ref(line, sym_token):
    pat = re.compile(re.escape(sym_token) + r'(?![A-Za-z0-9_.$-])')
    return pat.search(line) is not None


def _const_fnptr_replace_ssa_token(line, old_tok, new_tok):
    """Replace exact SSA token ``old_tok`` outside comments/strings."""
    core = strip_comment(line)
    if old_tok not in core:
        return line
    comment = line[len(core):]
    changed = [False]

    def _repl(m):
        tok = m.group(0)
        if tok == old_tok:
            changed[0] = True
            return new_tok
        return tok

    new_core = _SSA_OR_STRING_RE.sub(_repl, core)
    if not changed[0]:
        return line
    return new_core + comment


def _const_fnptr_parse_global(line, func_names):
    """Return ``(g_token, g_name, fn_token)`` for an eligible definition.

    Strict read-only gate for ``@G = [hidden] constant ptr @fn``:
    only a ``constant`` (never ``global``) definition, only
    non-interposable linkage (internal/private or an implicit default
    external definition, never weak/linkonce/...), non-zero addrspace
    and thread_local rejected, exact ``ptr`` type initialized with a
    named function symbol that is declared/defined in the same module.
    Write-access rejection is checked separately over the whole module.
    """
    core = strip_comment(line).strip()
    if not core.startswith("@"):
        return None
    m = _CONST_FNPTR_GLOBAL_RE.match(core)
    if not m:
        return None
    g_tok, rhs = m.group(1), m.group(2)
    parts = split_top_level(rhs)
    if not parts:
        return None
    head_toks = split_ws_top(parts[0].strip())
    if "constant" not in head_toks or "global" in head_toks:
        return None
    cidx = head_toks.index("constant")
    quals = head_toks[:cidx]
    rest = head_toks[cidx + 1:]
    for tok in head_toks:
        if tok.startswith("thread_local"):
            return None
        if tok in _CONST_FNPTR_FORBIDDEN_LINKAGE:
            return None
        am = _ADDRSPACE_RE.match(tok)
        if "addrspace" in tok and (am is None or int(am.group(1)) != 0):
            return None
    # Every qualifier before ``constant`` must be a known safe linkage /
    # visibility / preemption / unnamed-addr token (or addrspace(0)).
    for tok in quals:
        if tok not in _CONST_FNPTR_ALLOWED_QUALIFIERS:
            return None
    if len(rest) != 2 or rest[0] != "ptr":
        return None
    fn_tok = rest[1]
    if not re.fullmatch(_SYM_TOKEN_PAT, fn_tok):
        return None
    fn_name = _const_fnptr_norm_sym(fn_tok)
    if not fn_name or fn_name not in func_names:
        return None
    return (g_tok, _const_fnptr_norm_sym(g_tok), fn_tok)


def fold_constant_fnptr_global_loads(ir_text):
    """Fold loads from strictly read-only ``constant ptr @fn`` globals.

    Both GT and lifted IR often load a libc function pointer from a
    module-local ``constant`` pointer global (for example
    ``@secure_zero_memory.memset_v = hidden constant ptr @memset``)
    and then invoke it indirectly.  This helper rewrites every exact
    ordinary ``%res = load ptr, ptr @G`` (no atomic/volatile/offset
    GEP/non-ptr form) to direct ``@fn`` uses in the same function and
    deletes the load, so both sides become direct calls before v2c
    family matching.

    Soundness gates (whole-module):
      * ``@G`` must be a ``constant`` definition (not ``global``),
        with internal/private or implicit default non-interposable
        linkage (weak/linkonce/common/... and thread_local/addrspace
        rejected);
      * its type must be exactly ``ptr`` initialized with a named
        function ``@fn`` declared or defined in the same module;
      * the module must contain no ``store`` / ``atomicrmw`` /
        ``cmpxchg`` write reference to ``@G``.

    Every use replacement is an exact SSA token boundary (so ``%3``
    never rewrites ``%30``) and is scoped to the enclosing function.
    Returns ``(new_text, stats)``; unchanged input is returned as-is.
    """
    stats = collections.Counter()
    if not ir_text:
        return ir_text, dict(stats)
    lines = ir_text.splitlines()

    func_names = set()
    for line in lines:
        s = line.strip()
        if s.startswith(("declare ", "define ")):
            sig = parse_sig_line(line)
            if sig:
                func_names.add(sig["name"])

    # Function body line ranges (define ... }), used to scope SSA
    # replacement and skip global definitions.
    func_ranges = []
    func_line_indices = set()
    i = 0
    while i < len(lines):
        if lines[i].startswith("define "):
            start = i
            j = i + 1
            while j < len(lines) and lines[j].rstrip() != "}":
                j += 1
            if j < len(lines):
                func_ranges.append((start, j))
                func_line_indices.update(range(start, j + 1))
                i = j + 1
                continue
        i += 1

    # Collect eligible globals, rejecting any module-wide write access.
    eligible = {}
    for idx, line in enumerate(lines):
        if idx in func_line_indices or not line.startswith("@"):
            continue
        parsed = _const_fnptr_parse_global(line, func_names)
        if parsed is None:
            continue
        g_tok, g_name, fn_tok = parsed
        writable = False
        for other in lines:
            core_other = strip_comment(other)
            if _WRITE_OP_RE.search(core_other) \
                    and _const_fnptr_has_ref(core_other, g_tok):
                writable = True
                break
        if writable:
            stats["const_fnptr_globals_writable_rejected"] += 1
            continue
        if g_name and g_name not in eligible:
            eligible[g_name] = (fn_tok, g_tok)
            stats["const_fnptr_globals_eligible"] += 1

    if not eligible:
        return ir_text, dict(stats)

    deletions = set()
    replacements = {}
    for start, end in func_ranges:
        for idx in range(start + 1, end):
            line = lines[idx]
            core = strip_comment(line)
            m = _CONST_FNPTR_LOAD_RE.match(core)
            if not m:
                continue
            _indent, res_tok, g_tok = m.groups()
            g_name = _const_fnptr_norm_sym(g_tok)
            info = eligible.get(g_name)
            if info is None:
                continue
            fn_tok, _def_g_tok = info
            for j in range(start, end + 1):
                if j in deletions:
                    continue
                # Skip the load's own defining line.
                if j == idx:
                    continue
                base_line = replacements.get(j, lines[j])
                new_line = _const_fnptr_replace_ssa_token(
                    base_line, res_tok, fn_tok)
                if new_line != base_line:
                    replacements[j] = new_line
            deletions.add(idx)
            stats["const_fnptr_loads_folded"] += 1

    if not deletions:
        return ir_text, dict(stats)
    out_lines = []
    for idx, line in enumerate(lines):
        if idx in deletions:
            continue
        out_lines.append(replacements.get(idx, line))
    new_text = "\n".join(out_lines)
    if ir_text.endswith("\n"):
        new_text += "\n"
    return new_text, dict(stats)

# ---------------------------------------------------------------------------
# Case data (generalised: explicit file paths instead of a case directory)
# ---------------------------------------------------------------------------


class CaseData:
    """Everything canonicalization needs to know about one binary.

    ``manifest`` is the parsed ``gt_manifest.json`` dict (or ``None`` in
    single-``--gt-bc`` mode, where ``single_gt_bc`` holds that file).
    A relative manifest ``build_dir`` is resolved against the manifest
    file's directory so the stored copy is self-contained.
    """

    def __init__(self, debug_elf_path, stripped_elf_path, lifted_path,
                 manifest, alignment, manifest_path=None,
                 single_gt_bc=None, opt="", prog=""):
        self.opt = opt
        self.prog = prog
        self.case_dir = os.path.dirname(os.path.abspath(debug_elf_path)) if debug_elf_path else ""
        self.debug_elf_path = debug_elf_path
        self.stripped_elf_path = stripped_elf_path
        self.lifted_path = lifted_path
        self.manifest_path = manifest_path
        self.single_gt_bc = os.path.abspath(single_gt_bc) if single_gt_bc else None
        self.alignment = alignment
        if isinstance(manifest, dict):
            manifest = dict(manifest)
            bd = manifest.get("build_dir", "") or ""
            if bd and not os.path.isabs(bd):
                if manifest_path:
                    manifest["build_dir"] = os.path.normpath(
                        os.path.join(os.path.dirname(os.path.abspath(manifest_path)), bd))
                else:
                    manifest["build_dir"] = os.path.abspath(bd)
            self.manifest = manifest
        else:
            self.manifest = None
        self.build_dir = self.manifest.get("build_dir", "") if self.manifest else ""
        self.elf = align_mod.parse_elf_debug(
            debug_elf_path, stripped_elf_path=stripped_elf_path)
        # Read-only RELRO ``.got`` slots holding external function
        # pointers (R_X86_64_GLOB_DAT + STT_FUNC): folded in the lifted
        # module so GT's ``ptr @sym`` and the lifted GOT load agree.
        self.relro_got_function_slots = {}
        for candidate in (stripped_elf_path, debug_elf_path):
            if not candidate or not os.path.isfile(candidate):
                continue
            self.relro_got_function_slots = \
                parse_relro_got_function_slots(candidate)
            if self.relro_got_function_slots:
                break
        # Section contents come from the stripped ELF (bin.debug from
        # objcopy --only-keep-debug has no section payloads).
        self.section_data = {}  # name -> (addr, bytes)
        for candidate in (stripped_elf_path, debug_elf_path):
            if not candidate or not os.path.isfile(candidate):
                continue
            try:
                with open(candidate, "rb") as fh:
                    elf = ELFFile(fh)
                    for sec in elf.iter_sections():
                        if sec.header.sh_addr and sec.header.sh_type == "SHT_PROGBITS":
                            try:
                                self.section_data.setdefault(
                                    sec.name, (sec.header.sh_addr, sec.data()))
                            except Exception:
                                pass
            except Exception:
                pass
            if self.section_data:
                break
        with open(lifted_path) as fh:
            self.lifted_text = fh.read()
        self.lifted_lines = self.lifted_text.splitlines()
        self.lifted_globals = {}
        self.lifted_declares = {}
        for line in self.lifted_lines:
            if line.startswith("@") and " = " in line:
                m = re.match(r'@("?)([A-Za-z0-9_.$-]+)\1\s*=', line)
                if m:
                    self.lifted_globals[m.group(2)] = clean_decl_line(line)
            elif line.startswith("declare "):
                sig = parse_sig_line(line)
                if sig:
                    self.lifted_declares[sig["name"]] = {"line": clean_decl_line(line), "sig": sig}
        self.lifted_defines = self._parse_defines(self.lifted_lines)
        self.matched_by_lifted = {m["lifted_name"]: m for m in alignment.get("matched", [])}
        self.matched_by_gt = {m["gt_name"]: m for m in alignment.get("matched", [])}
        self.func_name_by_addr = {}
        for addr, entries in self.elf["funcs_by_addr"].items():
            for e in entries:
                if e["bind"] == "STB_GLOBAL":
                    self.func_name_by_addr[addr] = e["name"]
                    break
            else:
                self.func_name_by_addr[addr] = entries[0]["name"]
        for addr, dw in self.elf["dwarf_by_addr"].items():
            self.func_name_by_addr.setdefault(addr, dw["name"])
        # ``.plt.got`` stubs have no symtab/DWARF entry; their external
        # name (from the stripped ELF's relocations) is authoritative
        # for renaming ``@FUN_<plt_got_addr>`` callees (e.g. malloc).
        self.plt_got_funcs = dict(self.elf.get("plt_got_funcs", {}) or {})
        for addr, name in self.plt_got_funcs.items():
            self.func_name_by_addr[addr] = name
        self.objects = [
            o
            for o in self.elf["objects"]
            if o["section"] in (".data", ".bss", ".data.rel.ro", ".rodata")
            and not o["name"].startswith("__")
            or (
                o["section"] in (".data", ".bss", ".data.rel.ro", ".rodata")
                and o["name"] in ("__progname",)
            )
        ]
        self.lifted_datalayout = None
        for line in self.lifted_lines[:10]:
            if line.startswith("target datalayout"):
                self.lifted_datalayout = line.strip()
                break

    @staticmethod
    def _parse_defines(lines):
        defines = {}
        i = 0
        while i < len(lines):
            line = lines[i]
            if line.startswith("define "):
                sig = parse_sig_line(line)
                body = []
                j = i + 1
                while j < len(lines) and lines[j] != "}":
                    body.append(lines[j])
                    j += 1
                if sig:
                    defines[sig["name"]] = {"sig": sig, "header": line, "body": body}
                i = j + 1
            else:
                i += 1
        return defines

class CanonContext:
    def __init__(self, case_data, gt_name, gt_ll_text, level):
        self.cd = case_data
        self.gt_name = gt_name
        self.level = level  # A B C D
        self.counter = 0
        self.stats = {
            "rodata_symbolized": 0,
            "global_symbolized": 0,
            "func_symbolized": 0,
            "inttoptr_symbolized": 0,
            "plain_addr_symbolized": 0,
            "callee_renames": 0,
            "fun_value_renames": 0,
            "dropped_native_frame_keep": 0,
            "metadata_stripped": 0,
            "synthetic_globals": [],
            "aligned_external_callees": [],
            "aligned_internal_callees": [],
            "unadapted_callees": [],
            "dropped_void_call_results": 0,
            "sysv_callee_binding": 0,
            "vararg_tail_adapted": 0,
            "agg_slot0_aligned": 0,
            "indirect_calls_aligned": 0,
            "indirect_calls_unadapted": 0,
            "indirect_tail_args_dropped": 0,
            "i1_global_load_lowered": 0,
            "i1_global_store_lowered": 0,
        }
        self.needed_globals = {}  # name -> def line (insertion ordered)
        self.needed_decls = {}  # decl_name -> decl line
        self.plans = {}  # original callee -> plan dict
        self.gt_globals = {}  # name -> {line, bytes}
        self.gt_declares = {}  # name -> sig
        self.gt_define_line = ""
        self.gt_types = []  # %struct lines from gt.ll
        self.gt_ll_text = gt_ll_text
        self.dropped_call_results = {}  # SSA token -> original ret type
        # aggregate call result SSA -> (scalar SSA, GT ret type, slot0 type)
        # for calls aligned from a multi-register aggregate return to a
        # scalar/ptr GT return (only slot 0 / RAX is ever extracted).
        self.agg_slot0_results = {}
        self._current_body_lines = []
        self._gt_tail_cache = {}
        self._gt_indirect_sigs_cache = None
        self._bc_nr_checked = set()
        self._parse_gt_ll(gt_ll_text)
        self._gt_noreturn = self._detect_gt_noreturn(gt_ll_text)
        # synthetic rodata registry: base_addr -> (name, length)
        self.synthetics = {}
        # func decl requests deferred (name -> None): filled after plans
        self.extra_func_decls = {}

    # --- gt.ll parsing ---------------------------------------------------
    def _parse_gt_ll(self, text):
        for line in text.splitlines():
            if line.startswith("%") and " = type " in line:
                self.gt_types.append(line.strip())
            elif line.startswith("@") and " = " in line:
                m = re.match(r'@("?)([A-Za-z0-9_.$-]+)\1\s*=\s*(.*)$', line)
                if not m:
                    continue
                name = m.group(2)
                rest = clean_decl_line(line)
                data = None
                cm = re.search(r'c"((?:\\.|[^"\\])*)"', line)
                if cm:
                    data = decode_llvm_string(cm.group(1))
                elif "zeroinitializer" in line:
                    zm = re.search(r"\[(\d+) x i8\] zeroinitializer", line)
                    if zm:
                        data = bytes(int(zm.group(1)))
                self.gt_globals[name] = {"line": rest, "bytes": data}
            elif line.startswith("define "):
                sig = parse_sig_line(line)
                if sig and sig["name"] == self.gt_name:
                    self.gt_define_line = line.strip()
            elif line.startswith("declare "):
                sig = parse_sig_line(line)
                if sig:
                    self.gt_declares[sig["name"]] = sig

    @staticmethod
    def _detect_gt_noreturn(text):
        """Callees that are ``noreturn`` in the extracted GT module.

        Sources: real ``noreturn`` attributes on declare lines, real
        define-header attributes or conservative body proofs (see
        :func:`_infer_noreturn_defines`), and a direct GT ``call``
        immediately followed by ``unreachable`` (excluding conditional
        return functions such as GNU ``error``/``error_at_line``).
        Text is scanned comment/string-aware; results are cached per
        input text and returned as a fresh mutable set.
        """
        return set(_detect_gt_noreturn_cached(text or ""))

    def is_noreturn_name(self, name):
        """True when GT marks ``name`` noreturn (declare, call site or
        the definition in its own ``.gt.bc``)."""
        if not name:
            return False
        if name in self._gt_noreturn:
            return True
        if name not in self._bc_nr_checked:
            self._bc_nr_checked.add(name)
            try:
                bc = self.bc_for_gt_name(name)
            except Exception:
                bc = None
            if bc and name in _bc_noreturn_defines(bc):
                self._gt_noreturn.add(name)
                return True
        return False

    def noreturn_callees_in_pair(self):
        """Sorted GT-noreturn callee names called by this GT function."""
        candidates = set(self._gt_noreturn)
        in_gt = False
        for line in self.gt_ll_text.splitlines():
            if line.startswith("define "):
                sig = parse_sig_line(line)
                in_gt = bool(sig and sig["name"] == self.gt_name)
                continue
            if in_gt and line.strip() == "}":
                break
            if in_gt and re.search(r"\b(call|invoke)\b", line):
                for m in re.finditer(r'@("(?:[^"]+)"|[A-Za-z0-9_.$-]+)\s*\(', line):
                    candidates.add(m.group(1).strip('"'))
        return sorted(n for n in candidates if self.is_noreturn_name(n))

    def _replace_dropped_results(self, line):
        for tok, typ in self.dropped_call_results.items():
            lit = _literal_for_type(typ)
            line = re.sub(re.escape(tok) + r"(?![A-Za-z0-9_.$-])", lit, line)
        return line

    # --- name helpers -----------------------------------------------------
    def fun_to_gt(self, lifted_name):
        """GT/decl name for a FUN_<hex> or named lifted function."""
        if lifted_name in self.cd.matched_by_lifted:
            return self.cd.matched_by_lifted[lifted_name]["gt_name"]
        m = re.fullmatch(r"FUN_([0-9a-fA-F]+)", lifted_name or "")
        if m:
            return self.cd.func_name_by_addr.get(int(m.group(1), 16), lifted_name)
        return lifted_name

    def decl_name_for(self, orig_name):
        if self.level == "D":
            return orig_name
        return self.fun_to_gt(orig_name)

    def rename_fun_tokens(self, s, count_values=True):
        def repl(m):
            orig = m.group(1)
            new = self.decl_name_for(orig)
            if new != orig and count_values:
                self.stats["fun_value_renames"] += 1
            # A FUN_ value may be referenced only as a function pointer
            # (e.g. passed to the atexit thunk) without any direct call in
            # this body; make sure a declaration exists for the new name.
            if new != self.gt_name and new != f"{self.gt_name}_lifted":
                self.ensure_func_decl(new)
            return "@" + new

        return re.sub(r"@((?:FUN_[0-9a-fA-F]+))(?![A-Za-z0-9_.$-])", repl, s)

    def fresh(self, prefix="canon.cv"):
        self.counter += 1
        return f"%{prefix}{self.counter}"

    # --- address resolution ----------------------------------------------
    def register_global(self, name, def_line):
        if name in self.needed_globals:
            return
        self.needed_globals[name] = def_line
        # A copied GT definition may reference further GT globals in its
        # initializer (e.g. @longopts referencing @.str.32); pull those in
        # transitively or the module has undefined values.
        if name in self.gt_globals:
            for ref in re.findall(r"@([A-Za-z0-9_.$-]+)", def_line.split("=", 1)[-1]):
                if ref != name and ref in self.gt_globals:
                    self.register_global(ref, self.gt_globals[ref]["line"])

    def register_for_resolved(self, res):
        name = res["name"]
        if res["kind"] == "func":
            self.ensure_func_decl(name)
            return
        if name in self.needed_globals:
            return
        if res.get("def_line"):
            self.register_global(name, res["def_line"])
            if name.startswith("__rodata_") or name.startswith("__data_"):
                if name not in self.stats["synthetic_globals"]:
                    self.stats["synthetic_globals"].append(name)
        elif name in self.gt_globals:
            self.register_global(name, self.gt_globals[name]["line"])
        elif name in self.cd.lifted_globals:
            self.register_global(name, self.cd.lifted_globals[name])
        elif res["kind"] == "synthetic_rodata":
            self.register_global(name, res["def_line"])
        else:
            self.register_global(name, f"@{name} = external global i64, align 8")

    def ptr_expr(self, res):
        if res["offset"] == 0:
            return f"@{res['name']}"
        return f"getelementptr inbounds (i8, ptr @{res['name']}, i64 {res['offset']})"

    def count_kind(self, res, plain=False):
        if res["kind"] in ("gt_const", "synthetic_rodata"):
            self.stats["rodata_symbolized"] += 1
        elif res["kind"] == "global":
            self.stats["global_symbolized"] += 1
        elif res["kind"] == "func":
            self.stats["func_symbolized"] += 1
        if plain:
            self.stats["plain_addr_symbolized"] += 1

    # --- GT scalar ``global i1`` access normalization --------------------
    def _gt_scalar_i1_global(self, gname):
        """True when GT declares ``gname`` as a scalar ``global i1``."""
        g = self.gt_globals.get(gname)
        if not g:
            return False
        line = g.get("line") or ""
        if not re.search(r"\bglobal\s+i1\b", line):
            return False
        for am in re.finditer(r"\balign\s+(\d+)\b", line):
            if int(am.group(1)) != 1:
                return False
        return True

    def _normalize_one_i1_global(self, body_lines, gname, fresh_tmp):
        """Normalize read-only direct lifted i8 loads of a GT ``global i1``.

        The lifted IR reads one byte at the symbol while GT uses a
        single-bit global.  Loading ``i8`` from an ``i1`` object leaves
        the upper seven bits undefined/poison; lowering a direct
        ``load i8, ptr @sym`` to ``load i1 + zext i1 to i8`` keeps every
        read well-defined and type-consistent.

        Stores are never rewritten: an ``i8`` store into a one-bit
        object has no faithful single-bit lowering (which of the eight
        bits is observed?).  Any ``store i8`` (non-``store i1``) to the
        same symbol conservatively disqualifies the whole symbol (so
        neither its stores nor its loads are touched).  Any other
        non-direct/aggregate/volatile/atomic reference to the same
        symbol disqualifies it as well (never touch GEP/arrays).
        """
        sym = quote_name(gname)
        pat = re.compile(re.escape(sym) + r"(?![A-Za-z0-9_.$-])")
        load_re = re.compile(
            r'^(\s*)(%"[^"]+"|%[^\s=]+)\s*=\s*load\s+(i8|i1)\s*,\s*ptr\s+'
            + re.escape(sym)
            + r'(?![A-Za-z0-9_.$-])(?:\s*,\s*align\s+(\d+))?\s*$')
        store_re = re.compile(
            r'^(\s*)store\s+(i8|i1)\s+(.+),\s*ptr\s+'
            + re.escape(sym)
            + r'(?![A-Za-z0-9_.$-])(?:\s*,\s*align\s+(\d+))?\s*$')
        accesses = []
        for li, line in enumerate(body_lines):
            if not pat.search(line):
                continue
            if len(pat.findall(line)) != 1:
                return body_lines
            lm = load_re.match(line)
            if lm:
                accesses.append((li, "load", lm))
                continue
            sm = store_re.match(line)
            if sm:
                if sm.group(2) == "i8":
                    # No sound one-bit lowering for an i8 store: leave
                    # the whole global untouched.
                    return body_lines
                accesses.append((li, "store", sm))
                continue
            # Any other mention (GEP, call argument, ptrtoint, atomic,
            # volatile, scalar of another width, etc.) is left alone.
            return body_lines
        if not any(a[1] == "load" and a[2].group(3) == "i8"
                   for a in accesses):
            return body_lines

        repl = {}
        for li, kind, m in accesses:
            if kind != "load" or m.group(3) != "i8":
                continue
            indent, res, _ty, align = (
                m.group(1), m.group(2), m.group(3), m.group(4))
            tmp = fresh_tmp()
            suffix = f", align {align}" if align else ""
            repl[li] = [
                f"{indent}{tmp} = load i1, ptr {sym}{suffix}",
                f"{indent}{res} = zext i1 {tmp} to i8",
            ]
            self.stats["i1_global_load_lowered"] += 1
        out = []
        for li, line in enumerate(body_lines):
            out.extend(repl.get(li, [line]))
        return out

    def _normalize_i1_global_accesses(self, body_lines):
        working = list(body_lines)
        seen = set()
        # Share the fresh-name set/counter across every normalized
        # global: each fresh name must be unique in the whole function.
        # ``SSA_RE`` includes the leading ``%`` in group(0).
        used = [m.group(0) for m in re.finditer(
            SSA_RE, "\n".join(body_lines))]
        ctr = [0]

        def fresh_tmp():
            while True:
                ctr[0] += 1
                cand = f"%canon.i1g{ctr[0]}"
                if cand not in used:
                    used.append(cand)
                    return cand

        while True:
            gname = None
            for line in working:
                for m in re.finditer(
                        r'@("(?:[^"]+)"|[A-Za-z0-9_.$-]+)', line):
                    raw = m.group(1)
                    name = raw[1:-1] if raw.startswith('"') else raw
                    if name in seen:
                        continue
                    if name not in self.needed_globals:
                        continue
                    if not self._gt_scalar_i1_global(name):
                        continue
                    if not re.search(
                            r"\bglobal\s+i1\b",
                            self.needed_globals.get(name, "")):
                        continue
                    gname = name
                    break
                if gname is not None:
                    break
            if gname is None:
                return working
            seen.add(gname)
            working = self._normalize_one_i1_global(
                working, gname, fresh_tmp)

    def resolve_address(self, addr, indexed=False):
        """Resolve a bare virtual address to a symbolic global reference.

        ``indexed`` marks an address used as the base of an indexed
        access (``add %idx, BASE`` jump-table / table loads): a
        synthetic ``.rodata`` global for such a base must span the
        whole table (bounded by the next ``.rodata`` object / section
        end), not stop at the first embedded NUL byte.
        """
        if addr <= 0:
            return None
        candidates = []  # (score, res)
        # named objects (data-like sections)
        for o in self.cd.objects:
            oaddr, osize = o["addr"], o["size"]
            if addr == oaddr:
                # An exact named data/rodata object (STT_OBJECT at
                # offset 0) is authoritative only when the name is an
                # actual GT/lifted global: then it outranks the
                # byte-content guess in _gt_const_at (score 95), which
                # can otherwise misattribute an object whose opening
                # byte coincidentally matches a short GT string (e.g.
                # quoting_style_vals' first word/low byte is 0 and
                # @.str is a 1-byte zeroinitializer).  Unknown ELF
                # symbols keep the baseline 70 so a byte-matching GT
                # constant wins instead of materializing an opaque
                # ``external global i64`` placeholder.
                known_global = (
                    o["name"] in self.gt_globals
                    or o["name"] in (
                        getattr(self.cd, "lifted_globals", {}) or {}))
                score = 110 if known_global else 70
                candidates.append(
                    (score, {"name": o["name"], "offset": 0, "kind": "global", "section": o["section"]})
                )
            elif osize > 0 and oaddr < addr < oaddr + osize:
                score = 80 if o["section"] != ".rodata" else 40
                candidates.append(
                    (
                        score,
                        {
                            "name": o["name"],
                            "offset": addr - oaddr,
                            "kind": "global",
                            "section": o["section"],
                        },
                    )
                )
        # GT constants (.rodata strings/tables by byte content)
        gt_hit = self._gt_const_at(addr)
        if gt_hit:
            name, off = gt_hit
            score = 95 if off == 0 else 60
            candidates.append(
                (score, {"name": name, "offset": off, "kind": "gt_const", "section": ".rodata"})
            )
        # functions
        for faddr, fname in self.cd.func_name_by_addr.items():
            # size from symtab/dwarf if available
            fsize = 0
            for e in self.cd.elf["funcs_by_addr"].get(faddr, []):
                fsize = max(fsize, e["size"])
            if faddr in self.cd.elf["dwarf_by_addr"]:
                fsize = max(fsize, self.cd.elf["dwarf_by_addr"][faddr]["size"])
            if addr == faddr:
                candidates.append(
                    (90, {"name": fname, "offset": 0, "kind": "func", "section": ".text"})
                )
            elif fsize > 0 and faddr < addr < faddr + fsize:
                candidates.append(
                    (50, {"name": fname, "offset": addr - faddr, "kind": "func", "section": ".text"})
                )
        # Interval fallback for named globals whose ELF size is 0/unknown:
        # attribute an interior address to the nearest preceding object in
        # the same section (bounded by the next object / section end).
        # Score stays below exact-size interior matches (80/40), GT-constant
        # interior matches (60) and function interior matches (50), so this
        # only wins when nothing else resolved the address.
        for sec_name, (sbase, sdata) in self.cd.section_data.items():
            if not (sbase <= addr < sbase + len(sdata)):
                continue
            same_sec = sorted(
                (o for o in self.cd.objects if o["section"] == sec_name),
                key=lambda o: o["addr"])
            pred = None
            nxt = None
            for o in same_sec:
                if o["addr"] <= addr:
                    pred = o
                elif nxt is None:
                    nxt = o
                    break
            if pred is not None and not pred["size"]:
                end = nxt["addr"] if nxt else sbase + len(sdata)
                if addr < end:
                    candidates.append(
                        (30, {"name": pred["name"], "offset": addr - pred["addr"],
                              "kind": "global", "section": sec_name}))
            break
        if candidates:
            candidates.sort(key=lambda p: -p[0])
            res = candidates[0][1]
            # attach definition line where applicable
            if res["kind"] == "gt_const" and res["name"] in self.gt_globals:
                res["def_line"] = self.gt_globals[res["name"]]["line"]
            return res
        # synthetic fallbacks by section containment
        for sec_name, (base, data) in self.cd.section_data.items():
            if base <= addr < base + len(data):
                if sec_name == ".rodata":
                    return self._synthetic_rodata(addr, base, data, indexed=indexed)
                if sec_name in (".data", ".bss", ".data.rel.ro"):
                    # existing synthetic containing?
                    for sbase, (nm, slen) in self.synthetics.items():
                        if sbase <= addr < sbase + slen:
                            return {
                                "name": nm,
                                "offset": addr - sbase,
                                "kind": "synthetic_rodata" if sec_name == ".rodata" else "global",
                                "section": sec_name,
                            }
                    nm = f"__data_{addr:x}"
                    self.synthetics[addr] = (nm, 8)
                    return {
                        "name": nm,
                        "offset": 0,
                        "kind": "global",
                        "section": sec_name,
                        "def_line": f"@{nm} = external global i64, align 8",
                    }
                return None
        return None

    # Upper bound for a synthetic .rodata global materialized from the
    # stripped binary's section bytes.  Indexed tables (jump tables
    # reached via ``add %idx, BASE``) routinely span hundreds of bytes
    # with embedded NUL / 0xFF bytes (e.g. negative i32 offsets), far
    # beyond the old fixed 64-byte cap, which made indexed loads read
    # out of bounds of the synthetic global.  The bound is the next
    # known .rodata object (or the section end), capped at 4096
    # bytes; every byte still comes verbatim from the binary section,
    # so the larger global stays sound.
    _SYNTHETIC_RODATA_MAX = 4096

    def _synthetic_rodata_bound(self, addr, base, data):
        """Max bytes a synthetic global at ``addr`` may span: up to
        the next known ``.rodata`` object starting after ``addr`` (or
        the section end), capped at ``_SYNTHETIC_RODATA_MAX``."""
        end = base + len(data)
        for o in sorted(self.cd.objects, key=lambda o: o["addr"]):
            if o["section"] == ".rodata" and o["addr"] > addr:
                end = min(end, o["addr"])
                break
        return max(1, min(end - addr, self._SYNTHETIC_RODATA_MAX))

    def _synthetic_rodata(self, addr, base, data, indexed=False):
        bound = self._synthetic_rodata_bound(addr, base, data)
        for sbase, (nm, slen) in self.synthetics.items():
            if sbase <= addr < sbase + slen:
                if indexed:
                    # An earlier exact-address reference may have
                    # created a short (string-sized) synthetic; an
                    # indexed access through the same base needs the
                    # full table span.  Extend the registered global
                    # in place (module assembly has not happened yet).
                    soff = sbase - base
                    desired = self._synthetic_rodata_bound(sbase, base, data)
                    if desired > slen:
                        payload = data[soff : soff + desired]
                        def_line = (
                            f"@{nm} = private unnamed_addr constant "
                            f'[{desired} x i8] c"{encode_llvm_string(payload)}", align 1'
                        )
                        self.synthetics[sbase] = (nm, desired)
                        if nm in self.needed_globals:
                            self.needed_globals[nm] = def_line
                        return {
                            "name": nm,
                            "offset": addr - sbase,
                            "kind": "synthetic_rodata",
                            "section": ".rodata",
                            "def_line": def_line,
                        }
                soff = sbase - base
                return {
                    "name": nm,
                    "offset": addr - sbase,
                    "kind": "synthetic_rodata",
                    "section": ".rodata",
                    "def_line": self.needed_globals.get(nm) or (
                        f"@{nm} = private unnamed_addr constant [{slen} x i8] "
                        f'c"{encode_llvm_string(data[soff : soff + slen])}", align 1'
                    ),
                }
        off = addr - base
        if indexed:
            # Jump-table / indexed-table base: never stop at an
            # embedded NUL; span to the bound above.
            length = bound
        else:
            # length: to NUL if short string-like, else the full bound
            # (binary blobs / tables referenced exactly are likewise
            # not truncated at the old 64-byte cap).
            chunk = data[off : off + min(bound, 256)]
            nul = chunk.find(b"\x00")
            if nul >= 0 and nul <= 64 and all(9 <= b <= 126 or b in (10, 13) for b in chunk[:nul]):
                length = nul + 1
            else:
                length = bound
        payload = data[off : off + length]
        nm = f"__rodata_{addr:x}"
        def_line = (
            f"@{nm} = private unnamed_addr constant [{length} x i8] "
            f'c"{encode_llvm_string(payload)}", align 1'
        )
        self.synthetics[addr] = (nm, length)
        return {
            "name": nm,
            "offset": 0,
            "kind": "synthetic_rodata",
            "section": ".rodata",
            "def_line": def_line,
        }

    def _gt_const_at(self, addr):
        """(gt_global_name, offset) if addr points into a GT constant."""
        rodata = self.cd.section_data.get(".rodata")
        if not rodata:
            return None
        base, data = rodata
        off = addr - base
        if off < 0 or off >= len(data):
            # GT strings may live in .data.rel.ro (struct tables) -- those
            # are handled by named-object resolution, skip here.
            return None
        best_exact = None
        best_interior = None
        best_interior_len = 0
        # Match longer GT constants first so a valid 1-byte constant
        # (``[1 x i8] zeroinitializer`` or ``[1 x i8] c"x"``) maps to
        # its GT global only when no more specific longer payload
        # matches the address.  Empty byte payloads would match every
        # offset and are ignored.
        entries = [
            (name, g.get("bytes"))
            for name, g in self.gt_globals.items()
            if g.get("bytes")
        ]
        entries.sort(key=lambda item: -len(item[1]))
        for name, payload in entries:
            plen = len(payload)
            start = 0
            while True:
                idx = data.find(payload, start)
                if idx < 0:
                    break
                if idx == off:
                    best_exact = name
                    break
                if idx < off < idx + len(payload):
                    if best_interior is None or plen > best_interior_len:
                        best_interior = (name, off - idx)
                        best_interior_len = plen
                    break
                start = idx + 1
            if best_exact:
                break
        if best_exact:
            return (best_exact, 0)
        return best_interior

    # --- callee declarations ----------------------------------------------
    def bc_for_gt_name(self, gt_name):
        matched = self.cd.matched_by_gt.get(gt_name)
        if matched:
            return matched["gt_bc_path"]
        # single-bitcode mode: every name resolves to the one .gt.bc
        if getattr(self.cd, "single_gt_bc", None):
            return self.cd.single_gt_bc
        # via symtab-by-name + dwarf CU
        for e in self.cd.elf["funcs_by_name"].get(gt_name, []):
            dw = self.cd.elf["dwarf_by_addr"].get(e["addr"])
            if dw:
                tu_index = align_mod.build_tu_index(self.cd.manifest)
                bc, _ = align_mod.resolve_cu_to_bc(
                    dw["cu_file"], dw["cu_file_resolved"], tu_index
                )
                if bc:
                    return bc
        return None

    def gt_sig_for_name(self, gt_name):
        """Parse the GT define/declare signature for a function name."""
        if gt_name in self.gt_declares:
            return self.gt_declares[gt_name]
        bc = self.bc_for_gt_name(gt_name)
        if bc:
            defines = align_mod.bc_defines(bc)
            if gt_name in defines:
                return parse_sig_line(defines[gt_name])
        return None

    def _gt_call_tail_types(self, gt_callee_name, n_fixed):
        """GT vararg tail types per ordinal tail position for a callee.

        Scans the GT pair-function body in ``gt_ll_text`` for call sites
        to ``gt_callee_name`` and records, for each tail position beyond
        the ``n_fixed`` fixed parameters, the argument type used there.
        Only unanimous positions (every GT call site agrees) are kept;
        a conflicting position yields no entry, so lifted tail arguments
        there keep their original type.
        """
        key = (gt_callee_name, n_fixed)
        if key in self._gt_tail_cache:
            return self._gt_tail_cache[key]
        seen = {}
        conflict = set()
        in_gt = False
        for line in self.gt_ll_text.splitlines():
            if line.startswith("define "):
                sig = parse_sig_line(line)
                in_gt = bool(sig and sig["name"] == self.gt_name)
                continue
            if not in_gt:
                continue
            if line.strip() == "}":
                break
            if not re.search(r"\b(call|invoke)\b", line):
                continue
            try:
                site = parse_call_site(strip_comment(line))
            except Exception:
                site = None
            if site is None or site["name"] != gt_callee_name:
                continue
            for oi, atext in enumerate(site["args"][n_fixed:]):
                tt, _tv = parse_typed_operand(atext)
                if not tt:
                    continue
                if oi in seen and seen[oi] != tt:
                    conflict.add(oi)
                seen[oi] = tt
        result = {oi: t for oi, t in seen.items() if oi not in conflict}
        self._gt_tail_cache[key] = result
        return result

    # --- GT indirect-call signatures -------------------------------------
    @staticmethod
    def _parse_indirect_call_head(stripped_meta):
        """Parse an indirect ``call``/``invoke`` line, or return None.

        ``stripped_meta`` must already have ``!metadata`` attachments
        removed.  Returns result/tail/kind/callee token, the call
        prefix (return type + cc + optional explicit function-type
        list), the argument string and the cleaned suffix.
        """
        m = re.match(
            r'^(\s*)(?:(%("[^"]+"|[^\s=]+))\s*=\s*)?'
            r'(tail\s+|musttail\s+|notail\s+)?(call|invoke)\b(.*)$',
            stripped_meta,
        )
        if not m:
            return None
        result_name = m.group(2)
        tail = m.group(4) or ""
        kind = m.group(5)
        rest = m.group(6)
        cm = re.search(r'(%("[^"]+"|[A-Za-z0-9_.$-]+))\s*\(', rest)
        if not cm:
            return None
        callee_token = cm.group(1)
        prefix_before = rest[: cm.start()]
        open_idx = rest.index("(", cm.start())
        close_idx = find_matching(rest, open_idx)
        if close_idx < 0:
            return None
        args_str = rest[open_idx + 1 : close_idx]
        suffix = strip_attr_groups(strip_all_metadata(rest[close_idx + 1 :])).strip()
        # Optional explicit function-type list between the return type
        # and the callee, e.g. ``call i32 (ptr, ptr) %fp(...)``.  Only a
        # parenthesised group that is the last thing in the prefix (and
        # whose entries start with a type token) counts as a type list;
        # a parenthesised return attribute such as
        # ``dereferenceable(8)`` is followed by the return type token.
        type_list_types = None
        type_list_vararg = False
        prefix_clean = prefix_before
        pm = prefix_before.find("(")
        if pm >= 0:
            pc = find_matching(prefix_before, pm)
            if pc >= 0 and not prefix_before[pc + 1 :].strip():
                inside = prefix_before[pm + 1 : pc]
                parts = split_top_level(inside) if inside.strip() else []
                parsed_types = []
                is_type_list = True
                for part in parts:
                    if part.strip() == "...":
                        type_list_vararg = True
                    else:
                        toks = split_ws_top(part.strip())
                        if not toks:
                            is_type_list = False
                            break
                        parsed_types.append(toks[0])
                if is_type_list:
                    type_list_types = parsed_types
                    prefix_clean = prefix_before[:pm] + prefix_before[pc + 1 :]
        orig_ret = extract_ret_type(prefix_clean)
        cc_m = re.search(r"\b(fastcc|tailcc|coldcc)\b", prefix_clean)
        orig_cc = cc_m.group(1) if cc_m else None
        return {
            "result_name": result_name,
            "tail": tail,
            "kind": kind,
            "callee_token": callee_token,
            "prefix_before": prefix_before,
            "args_str": args_str,
            "suffix": suffix,
            "orig_ret": orig_ret,
            "orig_cc": orig_cc,
            "type_list_types": type_list_types,
            "type_list_vararg": type_list_vararg,
        }

    @staticmethod
    def _arg_type_and_signext(raw_arg):
        toks = split_ws_top((raw_arg or "").strip())
        if not toks:
            return "", False
        return toks[0], ("signext" in toks)

    def _gt_indirect_signatures(self):
        """Distinct indirect-call signatures used by the GT function.

        Scans only the GT pair-function body of ``gt_ll_text`` for
        ``call``/``invoke`` sites whose callee is an SSA value
        (``%fp(...)``).  Each entry is
        ``{ret, param_types, vararg, cc, arg_signext, noreturn}``;
        ``noreturn`` is set when the GT call is immediately followed
        by ``unreachable``.
        """
        if self._gt_indirect_sigs_cache is not None:
            return self._gt_indirect_sigs_cache
        sigs = []
        seen = set()
        in_gt = False
        lines = self.gt_ll_text.splitlines()
        for idx, raw_line in enumerate(lines):
            if raw_line.startswith("define "):
                sig = parse_sig_line(raw_line)
                in_gt = bool(sig and sig["name"] == self.gt_name)
                continue
            if not in_gt:
                continue
            if raw_line.strip() == "}":
                break
            if not re.search(r"\b(call|invoke)\b", raw_line):
                continue
            parsed = self._parse_indirect_call_head(
                strip_all_metadata(raw_line))
            if parsed is None:
                continue
            arg_strs = (split_top_level(parsed["args_str"])
                        if parsed["args_str"].strip() else [])
            arg_types = []
            arg_signext = []
            for atext in arg_strs:
                if atext.strip() == "...":
                    continue
                atype, asign = self._arg_type_and_signext(atext)
                arg_types.append(atype)
                arg_signext.append(asign)
            if parsed["type_list_types"] is not None:
                param_types = list(parsed["type_list_types"])
                vararg = bool(parsed["type_list_vararg"])
            elif "..." in [a.strip() for a in arg_strs]:
                param_types = arg_types
                vararg = True
            else:
                param_types = arg_types
                vararg = False
            # signext flags are only meaningful for the fixed prefix.
            arg_signext = (arg_signext + [False] * len(param_types))[: len(param_types)]
            noreturn = False
            for nxt in lines[idx + 1 :]:
                ns = nxt.strip()
                if not ns:
                    continue
                noreturn = ns.startswith("unreachable")
                break
            entry = {
                "ret": parsed["orig_ret"],
                "param_types": param_types,
                "vararg": vararg,
                "cc": parsed["orig_cc"],
                "arg_signext": arg_signext,
                "noreturn": noreturn,
            }
            key = (entry["ret"], tuple(entry["param_types"]), entry["vararg"],
                   entry["cc"], tuple(entry["arg_signext"]))
            if key not in seen:
                seen.add(key)
                sigs.append(entry)
        self._gt_indirect_sigs_cache = sigs
        return sigs

    def _match_gt_indirect_sig(self, orig_ret, lifted_arg_types, lifted_cc):
        """The unique GT indirect signature a lifted call may align to.

        Two-stage matching with strict vetoes:

        1. Exact arity wins.  If any GT indirect signature has exactly
           ``n_lifted`` fixed parameters, only those exact-arity
           signatures are considered; exactly one compatible match is
           returned, and zero/ambiguous matches return ``None`` without
           ever falling back to a shorter signature.
        2. Only when no exact-arity GT signature exists may trailing
           lifted arguments be dropped as lifter register/stack
           artefacts (mirroring the direct-call ``DROP`` path), and
           only for a unique strictly-shorter non-vararg signature
           compatible with the leading prefix.  A longer GT signature
           (missing parameters must never be fabricated) or a competing
           shorter vararg signature (trailing lifted arguments may be
           vararg payload) vetoes the drop.

        Conservative (soundness invariants): a non-conflicting calling
        convention and SysV-ABI-compatible parameter and return types
        are required; ambiguous or mismatched calls are left untouched
        by the caller.
        """
        def compatible(sig):
            if sig["cc"] and lifted_cc and sig["cc"] != lifted_cc:
                return False
            cc_out = lifted_cc or sig["cc"]
            if cc_out not in (None, "ccc", "fastcc", "tailcc", "coldcc"):
                return False
            if is_aggregate_type(sig["ret"]) or is_aggregate_type(orig_ret):
                return False
            if any(is_aggregate_type(t)
                   for t in list(sig["param_types"]) + list(lifted_arg_types)):
                return False
            if not all(_indirect_types_compatible(lt, gt)
                       for lt, gt in zip(lifted_arg_types, sig["param_types"])):
                return False
            # Return: ABI-compatible, or a GT ``void`` return whose
            # lifted register result may be dropped under the guard in
            # ``_indirect_void_drop_ok``.  A GT non-void return with a
            # lifted ``void`` call can never match (no fabrication).
            if sig["ret"] == "void" and orig_ret != "void":
                pass  # handled by the void-drop guard before rewriting
            elif not _indirect_types_compatible(orig_ret, sig["ret"]):
                return False
            return True

        all_sigs = self._gt_indirect_signatures()
        n_lifted = len(lifted_arg_types)
        # Stage 1: exact-arity signatures take precedence; never
        # downgrade to a shorter signature when exact candidates exist.
        exact = [s for s in all_sigs
                 if len(s["param_types"]) == n_lifted]
        if exact:
            candidates = [s for s in exact if compatible(s)]
            if len(candidates) != 1:
                return None
            return candidates[0]
        # Stage 2: no exact-arity GT signature exists.
        # B2 veto: a longer GT signature means missing parameters could
        # be fabricated; do not skip it and match a shorter signature.
        if any(len(s["param_types"]) > n_lifted for s in all_sigs):
            return None
        # B1 veto: a competing shorter vararg signature could consume
        # the trailing lifted arguments as vararg payload.
        if any(len(s["param_types"]) < n_lifted and s["vararg"]
               for s in all_sigs):
            return None
        # B3 veto: only a single strictly-shorter non-vararg signature
        # may drop the trailing arguments, and only if fully compatible.
        if len(all_sigs) != 1:
            return None
        sig = all_sigs[0]
        return sig if compatible(sig) else None

    def _indirect_void_drop_ok(self, result_name, gt_indirect_sig):
        """Whether dropping a lifted indirect-call result is sound when
        the matched GT signature returns ``void``.

        Mirrors the direct-call void-alignment guard: the lifted
        result must be dead, or only returned from the lifted body
        whose GT counterpart returns ``void`` (the wrapper discards
        the lifted return value), or the GT callee is ``noreturn``
        (continuation uses are unreachable).  Any other live use
        leaves the call untouched.
        """
        if not result_name:
            return True
        if gt_indirect_sig.get("noreturn"):
            return True
        body = getattr(self, "_current_body_lines", []) or []
        tok_re = re.compile(re.escape(result_name) + r"(?![A-Za-z0-9_.$-])")
        def_re = re.compile(
            r"^\s*" + re.escape(result_name) + r"(?![A-Za-z0-9_.$-])\s*=")
        uses = []
        for line in body:
            if not tok_re.search(line):
                continue
            if def_re.match(line):
                if len(tok_re.findall(line)) > 1:
                    return False
                continue
            uses.append(line)
        if not uses:
            return True
        gt_func_ret = None
        if self.gt_define_line:
            fsig = parse_sig_line(self.gt_define_line)
            if fsig:
                gt_func_ret = fsig["ret"]
        if gt_func_ret != "void":
            return False
        ret_re = re.compile(
            r"^\s*ret\b[^%\n]*" + re.escape(result_name)
            + r"(?![A-Za-z0-9_.$-])\s*(?:;.*)?$")
        for line in uses:
            if len(tok_re.findall(line)) != 1 or not ret_re.match(line):
                return False
        return True

    def ensure_func_decl(self, decl_name):
        if not decl_name:
            return
        if decl_name in (self.gt_name, f"{self.gt_name}_lifted"):
            return
        if decl_name in self.needed_decls:
            return
        if any(p["decl_name"] == decl_name for p in self.plans.values()):
            return
        # Never emit a function declaration for a symbol that is already
        # defined/registered as a global variable in this output module.
        if decl_name in self.needed_globals:
            return
        if decl_name in self.gt_globals or decl_name in getattr(
                self.cd, "lifted_globals", {}):
            return
        if decl_name in self.extra_func_decls:
            return
        self.extra_func_decls[decl_name] = True
        gt_sig = self.gt_sig_for_name(decl_name)
        # Prefer the GT module's declaration signature: the two sides
        # must agree on the symbol's type (e.g. GT's ``i32 @strcmp(ptr,
        # ptr)`` vs the lifted stub's ``i64 @strcmp(i64, i64)``).
        if gt_sig and not is_aggregate_type(gt_sig["ret"]) and all(
                not is_aggregate_type(p["type"]) for p in gt_sig["params"]):
            self.needed_decls[decl_name] = self._decl_line(
                decl_name, gt_sig, noreturn=self.is_noreturn_name(decl_name))
            return
        # Otherwise take the lifted-side signature (a lifted define, the
        # backward FUN->GT mapping, or a lifted declaration).
        lsig = None
        if decl_name in self.cd.lifted_defines:
            lsig = self.cd.lifted_defines[decl_name]["sig"]
        else:
            for ln, d in self.cd.lifted_defines.items():
                if self.fun_to_gt(ln) == decl_name:
                    lsig = d["sig"]
                    break
        if lsig is None and decl_name in self.cd.lifted_declares:
            lsig = self.cd.lifted_declares[decl_name]["sig"]
        if lsig is None:
            lsig = self._external_func_sig(decl_name)
        if lsig is not None:
            self.needed_decls[decl_name] = self._decl_line(
                decl_name, lsig,
                noreturn=self.is_noreturn_name(decl_name))
        elif gt_sig:
            self.needed_decls[decl_name] = self._decl_line(
                decl_name, gt_sig,
                noreturn=self.is_noreturn_name(decl_name))
        else:
            self.needed_decls[decl_name] = f"declare void {quote_name(decl_name)}()"

    def _decl_line(self, decl_name, sig, noreturn=False):
        cc = ""
        if sig.get("cc") in ("fastcc", "tailcc", "coldcc"):
            cc = sig["cc"] + " "
        params = ", ".join(sig["param_types"])
        if sig["vararg"]:
            params = (params + ", ...") if params else "..."
        suffix = " noreturn" if noreturn else ""
        return f"declare {cc}{sig['ret']} {quote_name(decl_name)}({params}){suffix}"

    def _external_func_tables(self):
        """Optional ``case_data`` external-function tables, if any."""
        tables = []
        for attr in ("external_functions", "external_funcs",
                     "external_function_sigs", "external_fn_sigs",
                     "external_decls"):
            tbl = getattr(self.cd, attr, None)
            if isinstance(tbl, dict) and tbl:
                tables.append(tbl)
            elif isinstance(tbl, (set, list, tuple)) and tbl:
                tables.append({name: None for name in tbl})
        return tables

    def _external_func_sig(self, name):
        for tbl in self._external_func_tables():
            if name not in tbl:
                continue
            entry = tbl[name]
            if isinstance(entry, dict):
                sig = entry.get("sig")
                if isinstance(sig, dict):
                    return sig
                if "ret" in entry and "param_types" in entry:
                    return entry
                line = entry.get("line")
                if isinstance(line, str):
                    return parse_sig_line(line)
            elif isinstance(entry, str):
                return parse_sig_line(entry)
            return None
        return None

    _BODY_SYMBOL_RE = re.compile(
        r'@"((?:\\.|[^"\\])*)"|@([A-Za-z0-9_.$-]+)')

    @staticmethod
    def _mask_ir_strings(line):
        # Blank ordinary LLVM string literals (c"...", !"...", "...")
        # while preserving quoted global identifiers (@"..."), so an
        # '@' inside a string is never mistaken for a symbol reference.
        return re.sub(r'(?<!@)"(?:\\.|[^"\\])*"', '""', line)

    def _ensure_body_func_decls(self, body_lines):
        """Declare external functions referenced outside callee position.

        A lifted body may directly reference an external function symbol
        in an argument/constant expression (e.g. C++ P0-T2 emitting
        ``i64 ptrtoint (ptr @strcmp to i64)``) without any direct call;
        such symbols never go through ``build_plans`` or
        ``rename_fun_tokens``.  Scan the rewritten body and declare every
        referenced symbol known to be a function declaration in the
        lifted or GT module.
        """
        for line in body_lines:
            if "@" not in line:
                continue
            scan = self._mask_ir_strings(strip_comment(line))
            for m in self._BODY_SYMBOL_RE.finditer(scan):
                if m.group(1) is not None:
                    name = decode_llvm_string(m.group(1)).decode(
                        "utf-8", "replace")
                else:
                    name = m.group(2)
                if not name:
                    continue
                # LLVM intrinsics / notdec userops are handled as callees
                # via build_plans, never declared from a stray scan.
                if name.startswith(("llvm.", "notdec.")):
                    continue
                # Current function (wrapper + _lifted define) and symbols
                # already declared/defined or registered as globals must
                # not receive a conflicting duplicate declaration.
                if name in (self.gt_name, f"{self.gt_name}_lifted"):
                    continue
                if self.fun_to_gt(name) == self.gt_name:
                    continue
                if name in self.needed_decls or name in self.needed_globals:
                    continue
                if name in self.gt_globals or name in getattr(
                        self.cd, "lifted_globals", {}):
                    continue
                known_func = (
                    name in self.cd.lifted_declares
                    or name in self.gt_declares
                    or any(name in tbl for tbl in self._external_func_tables())
                )
                if not known_func:
                    continue
                self.ensure_func_decl(name)

    def build_plans(self, body_lines):
        targets = []
        for line in body_lines:
            for m in re.finditer(r"\b(?:call|invoke)\b[^@%]*@([A-Za-z0-9_.$-]+)\s*\(", line):
                if m.group(1) not in targets:
                    targets.append(m.group(1))
        for target in targets:
            if target == "notdec.register.native_frame.keep":
                continue
            plan = self._plan_for(target, body_lines)
            self.plans[target] = plan
            if plan.get("decl_line") and plan["decl_name"] not in self.needed_decls:
                self.needed_decls[plan["decl_name"]] = plan["decl_line"]
            if plan["aligned"]:
                key = "aligned_internal_callees" if plan["internal"] else "aligned_external_callees"
                if plan["decl_name"] not in self.stats[key]:
                    self.stats[key].append(plan["decl_name"])
            elif plan["decl_name"] not in self.stats["unadapted_callees"]:
                self.stats["unadapted_callees"].append(
                    f"{plan['decl_name']}:{plan.get('unadapted_reason','kept_lifted_sig')}"
                )

    def _plan_for(self, target, body_lines):
        decl_name = self.decl_name_for(target)
        internal = target in self.cd.lifted_defines or target.startswith("FUN_") or target in self.cd.lifted_declares and target.startswith("FUN_")
        # intrinsic / notdec userop: copy cleaned lifted declare line
        if target.startswith("llvm.") or target.startswith("notdec."):
            decl = self.cd.lifted_declares.get(target, {}).get("line")
            if decl is None:
                decl = f"declare void @{target}()"
            sig = self.cd.lifted_declares.get(target, {}).get("sig")
            return {
                "decl_name": target,
                "decl_line": decl,
                "aligned": False,
                "internal": False,
                "ret": sig["ret"] if sig else "void",
                "param_types": sig["param_types"] if sig else [],
                "vararg": sig["vararg"] if sig else False,
                "cc": None,
                "noreturn": False,
                "unadapted_reason": "intrinsic_or_userop_kept",
            }
        lifted_sig = None
        if target in self.cd.lifted_defines:
            lifted_sig = self.cd.lifted_defines[target]["sig"]
            internal = True
        elif target in self.cd.lifted_declares:
            lifted_sig = self.cd.lifted_declares[target]["sig"]
        # decide alignment (level A only)
        gt_sig = None
        eff_decl_name = decl_name
        if self.level == "A":
            if internal or target.startswith("FUN_"):
                gt_sig = self.gt_sig_for_name(decl_name)
            elif decl_name in self.gt_declares:
                gt_sig = self.gt_declares[decl_name]
            else:
                # gnulib ``rpl_`` alias: at O2 the compiler may inline
                # the replacement wrapper (e.g. ``rpl_fcntl``) into the
                # caller, leaving a direct libc call (``@fcntl``) where
                # GT calls ``@rpl_fcntl`` (and vice versa).  Alive2
                # treats differently-named externals as different
                # functions, so align through the alias when GT
                # declares exactly that name.  Only used when the
                # alignment below succeeds; otherwise the kept-lifted
                # path still uses the original name.
                alias = None
                if ("rpl_" + decl_name) in self.gt_declares:
                    alias = "rpl_" + decl_name
                elif decl_name.startswith("rpl_") and decl_name[4:] in self.gt_declares:
                    alias = decl_name[4:]
                if alias is not None:
                    eff_decl_name = alias
                    gt_sig = self.gt_declares[alias]
            if gt_sig is not None and lifted_sig is not None:
                # Align to the GT signature whenever it is simple, even
                # when the lifted side is a pure ``(...)`` vararg stub
                # (``i64 @FUN_7010(...)`` for GT ``void @xalloc_die()``,
                # ``i64 @FUN_2428(...)`` for GT ``ptr @malloc(i64)``)
                # or when only the return void-ness differs (the lifted
                # result is then dropped in ``transform_call_line``).
                # ``sig_is_simple_for_callee`` already rejects aggregate
                # params/returns and float mismatches.  The one unsafe
                # shape kept out is a fixed (non-vararg) lifted
                # declaration aligned to a vararg GT signature: its
                # calls can never supply the GT vararg tail.
                ok = sig_is_simple_for_callee(gt_sig, lifted_sig)
                if gt_sig["vararg"] and not lifted_sig["vararg"] and lifted_sig["param_types"]:
                    ok = False
                if ok and gt_sig["ret"] == "void" and lifted_sig["ret"] != "void" \
                        and not self.is_noreturn_name(decl_name):
                    # Dropping the lifted result is only sound when it
                    # is dead (``@error`` in ``xalloc_die``) or the
                    # callee never returns (handled above).  A live
                    # result of a returning void callee keeps the
                    # lifted signature.
                    res_re = re.compile(
                        r"^\s*(%\"[^\"]+\"|%[^\s=]+)\s*=\s*(?:tail\s+|musttail\s+|notail\s+)?(?:call|invoke)\b[^@%]*@"
                        + re.escape(target) + r"(?![A-Za-z0-9_.$-])\s*\(")
                    dropped = []
                    for bl in body_lines:
                        rm = res_re.search(bl)
                        if rm:
                            dropped.append(rm.group(1))
                    for tok in dropped:
                        pat = re.compile(re.escape(tok) + r"(?![A-Za-z0-9_.$-])")
                        uses = sum(len(pat.findall(bl)) for bl in body_lines)
                        if uses > 1:  # definition plus a real use
                            ok = False
                            break
                if ok:
                    nr = self.is_noreturn_name(eff_decl_name)
                    return {
                        "decl_name": eff_decl_name,
                        # Self-recursion: the GT wrapper defined in this
                        # module provides @<gt_name>; declaring it again
                        # would be an invalid redefinition.
                        "decl_line": None
                        if eff_decl_name == self.gt_name
                        else self._decl_line(eff_decl_name, gt_sig, noreturn=nr),
                        "aligned": True,
                        "internal": internal,
                        "ret": gt_sig["ret"],
                        "param_types": list(gt_sig["param_types"]),
                        "vararg": gt_sig["vararg"],
                        "cc": gt_sig.get("cc"),
                        "noreturn": nr,
                        "gt_sig": gt_sig,
                        "lifted_sig": lifted_sig,
                        "gt_tail_types": (
                            self._gt_call_tail_types(
                                eff_decl_name, len(gt_sig["param_types"]))
                            if gt_sig["vararg"] else {}
                        ),
                        "unadapted_reason": "",
                    }
        # kept lifted signature
        if lifted_sig is not None:
            if self.fun_to_gt(target) == self.gt_name:
                # Self-call with the lifted signature goes straight to the
                # _lifted body defined in this module.
                return {
                    "decl_name": f"{self.gt_name}_lifted",
                    "decl_line": None,
                    "aligned": False,
                    "internal": internal,
                    "ret": lifted_sig["ret"],
                    "param_types": list(lifted_sig["param_types"]),
                    "vararg": lifted_sig["vararg"],
                    "cc": lifted_sig.get("cc"),
                    "noreturn": False,
                    "unadapted_reason": "self_call_to_lifted_body",
                }
            nr = self.is_noreturn_name(decl_name)
            if target in self.cd.lifted_declares and decl_name == target and not target.startswith("FUN_"):
                kept_decl = self.cd.lifted_declares[target]["line"]
            else:
                kept_decl = self._decl_line(decl_name, lifted_sig, noreturn=nr)
            if nr and "noreturn" not in kept_decl:
                kept_decl = kept_decl.rstrip() + " noreturn"
            return {
                "decl_name": decl_name,
                "decl_line": kept_decl,
                "aligned": False,
                "internal": internal,
                "ret": lifted_sig["ret"],
                "param_types": list(lifted_sig["param_types"]),
                "vararg": lifted_sig["vararg"],
                "cc": lifted_sig.get("cc"),
                "noreturn": nr,
                "unadapted_reason": "kept_lifted_signature" if self.level == "A" else f"level_{self.level}_kept_lifted",
            }
        # no lifted sig known: construct from GT or call site (rare)
        if gt_sig is not None:
            return {
                "decl_name": decl_name,
                "decl_line": self._decl_line(
                    decl_name, gt_sig,
                    noreturn=self.is_noreturn_name(decl_name)),
                "aligned": self.level == "A",
                "internal": internal,
                "ret": gt_sig["ret"],
                "param_types": list(gt_sig["param_types"]),
                "vararg": gt_sig["vararg"],
                "cc": gt_sig.get("cc"),
                "noreturn": self.is_noreturn_name(decl_name),
                "unadapted_reason": "no_lifted_sig",
            }
        return {
            "decl_name": decl_name,
            "decl_line": f"declare void @{decl_name}()",
            "aligned": False,
            "internal": internal,
            "ret": "void",
            "param_types": [],
            "vararg": False,
            "cc": None,
            "noreturn": self.is_noreturn_name(decl_name),
            "unadapted_reason": "unknown_callee",
        }

    # --- body transformation ----------------------------------------------
    def symbolize_plain_enabled(self):
        return self.level in ("A", "B")

    def symbolize_inttoptr_enabled(self):
        return self.level in ("A", "B", "C")

    def generic_line(self, line, addr_int_ssas):
        # strip metadata attachments (count them)
        n_meta = len(re.findall(rf"!{_LLVM_META_NAME_PAT}\s+!\d+", line))
        if n_meta:
            self.stats["metadata_stripped"] += n_meta
            line = strip_all_metadata(line)
        line = strip_attr_groups(line)

        # slot-0 extract of an aggregate call result aligned to a
        # scalar GT return (see transform_call_line)
        rewritten = self._rewrite_agg_extract(line)
        if rewritten != line:
            return rewritten

        is_store = re.match(r"\s*store\b", line) is not None
        is_select = re.search(r"\bselect\s+i1\b", line) is not None
        is_phi = re.search(r"=\s*phi\b", line) is not None
        m_bin = re.match(
            r'\s*(%("[^"]+"|[^\s=]+))\s*=\s*(add|sub|or|xor|and|shl|lshr|ashr)\b', line
        )
        is_addr_binop = bool(m_bin and m_bin.group(1) in addr_int_ssas)

        if self.symbolize_plain_enabled() and (is_store or is_select or is_addr_binop):
            line = self._replace_typed_literals(
                line, rodata_only=is_addr_binop, indexed=is_addr_binop)
        elif self.symbolize_plain_enabled() and m_bin:
            # Binary-op literal that is the exact start of a known
            # string/global/function is an address reconstruction
            # (e.g. `or disjoint i64 %idx, 26624` forming a rodata ptr).
            line = self._replace_typed_literals(line, exact_only=True)
        if self.symbolize_plain_enabled() and is_phi:
            line = self._replace_phi_literals(line)
        if self.symbolize_inttoptr_enabled():
            line = self._replace_inttoptr_consts(line)
        line = self.rename_fun_tokens(line)
        # also record plain globals referenced (@stderr etc.) as needed
        for gm in re.finditer(r"@([A-Za-z0-9_.$-]+)", line):
            gname = gm.group(1)
            if re.fullmatch(r"FUN_[0-9a-fA-F]+", gname):
                continue
            if gname in self.gt_globals or gname in self.cd.lifted_globals:
                # only register globals that are not functions: check decl/define
                if gname not in self.cd.lifted_defines and gname not in self.plans and not any(
                    p["decl_name"] == gname for p in self.plans.values()
                ):
                    res_kind = "global"
                    if gname in self.gt_globals:
                        self.register_global(gname, self.gt_globals[gname]["line"])
                    elif gname in self.cd.lifted_globals:
                        self.register_global(gname, self.cd.lifted_globals[gname])
        return line

    def _synthetic_string_plausible(self, addr):
        """Synthetic .rodata literal: require a C-string-like start.

        Arbitrary integer constants whose numeric value happens to
        fall inside .rodata (e.g. openat flags / replacement-char
        code points) must not create a synthetic global.  Genuine
        string-address immediates point at a printable/UTF-8
        NUL-terminated run beginning at the address (not the
        middle of another string).
        """
        rodata = self.cd.section_data.get(".rodata")
        if not rodata:
            return False
        base, data = rodata
        off = addr - base
        if off < 0 or off >= len(data):
            return False
        if data[off] == 0:
            return True
        if (off > 0 and 0x20 <= data[off - 1] <= 0x7e
                and 0x20 <= data[off] <= 0x7e):
            return False  # interior tail of a printable string
        end = data.find(b"\x00", off, min(len(data), off + 4097))
        if end < 0:
            return False
        try:
            chunk = data[off:end].decode("utf-8")
        except UnicodeDecodeError:
            return False
        return all(ch in "\t\n\r" or 0x20 <= ord(ch) <= 0x7e
                   or ord(ch) >= 0x80 for ch in chunk)

    def _plain_literal_resolution_ok(self, addr, res,
                                     rodata_only=False, exact_only=False):
        """Shared post-resolution gate for bare integer literals.

        Used by both ``_replace_typed_literals`` (store/select/binop
        immediates) and ``_replace_phi_literals`` (PHI incoming integer
        constants) so both contexts reject the same address
        coincidences:

        * a function-kind match is always coincidental for a bare
          integer literal (real function pointers are materialized as
          ``ptrtoint (ptr @FUN...)`` already);
        * ``exact_only``/``rodata_only`` address-arithmetic contexts
          keep their established base/offset resolution;
        * otherwise a named-object interior is allowed only for a
          small field offset (``<= 256``), while a synthetic
          ``.rodata`` symbol must be an exact C-string-like start (so
          arbitrary integer constants never create a synthetic global).
        """
        if res["kind"] == "func":
            return False
        if exact_only or rodata_only:
            return True
        if res["offset"] != 0 and not (
                res["kind"] == "global" and res["offset"] <= 256):
            return False
        if res["kind"] == "synthetic_rodata" and (
                res["offset"] != 0
                or not self._synthetic_string_plausible(addr)):
            return False
        return True

    def _replace_typed_literals(self, line, rodata_only=False, exact_only=False, indexed=False):
        def repl(m):
            typ, num = m.group(1), m.group(2)
            try:
                addr = int(num)
            except ValueError:
                return m.group(0)
            res = self.resolve_address(addr, indexed=indexed)
            if res is None:
                return m.group(0)
            if exact_only and not (
                res["offset"] == 0 and res["kind"] in ("gt_const", "global", "func")
            ):
                return m.group(0)
            if rodata_only and res.get("section") not in (".rodata", ".data.rel.ro", ".data", ".bss"):
                return m.group(0)
            # A plain integer literal must never be rewritten into a
            # function address, an arbitrary far-interior named-object
            # address or a non-string synthetic .rodata slice.  Shared
            # with PHI incoming constants (see helper).
            if not self._plain_literal_resolution_ok(
                    addr, res, rodata_only=rodata_only,
                    exact_only=exact_only):
                return m.group(0)
            # avoid symbolizing small immediates that merely fall inside a
            # huge object: require exact start for store/select unless the
            # resolution is a named-object interior with small offset
            self.register_for_resolved(res)
            self.count_kind(res, plain=True)
            width = typ
            inner = self.ptr_expr(res)
            inner_typed = inner if inner.startswith("@") else inner
            return f"{typ} ptrtoint (ptr {inner_typed} to {width})" if False else f"{typ} ptrtoint (ptr {inner} to {width})"

        # The replacement above keeps the existing "i64 " prefix from the
        # match groups: we consumed "i64 <num>" and emit "i64 ptrtoint(...)".
        return re.sub(r"\b(i\d+)\s+(\d{4,})\b", repl, line)

    def _replace_phi_literals(self, line):
        m = re.search(r"=\s*phi\s+(i\d+)\b", line)
        width = m.group(1) if m else "i64"

        def repl(num):
            try:
                addr = int(num)
            except ValueError:
                return num
            res = self.resolve_address(addr)
            if res is None:
                return num
            if not self._plain_literal_resolution_ok(addr, res):
                return num
            self.register_for_resolved(res)
            self.count_kind(res, plain=True)
            return f"ptrtoint (ptr {self.ptr_expr(res)} to {width})"

        return re.sub(
            r"(\[\s*)(\d{4,})(\s*,)",
            lambda m: m.group(1) + repl(m.group(2)) + m.group(3),
            line)

    def _replace_inttoptr_consts(self, line):
        def repl(m):
            addr = int(m.group(1))
            res = self.resolve_address(addr)
            if res is None:
                return m.group(0)
            self.register_for_resolved(res)
            self.stats["inttoptr_symbolized"] += 1
            self.count_kind(res, plain=False)
            return self.ptr_expr(res)

        return re.sub(r"inttoptr\s*\(\s*i\d+\s+(\d+)\s+to\s+ptr\s*\)", repl, line)

    def compute_addr_int_ssas(self, body_lines):
        """SSAs whose integer value derives from a ptrtoint/inttoptr chain."""
        # def map: result -> operand SSAs (binary ops)
        defs = {}
        seeds = set()
        for line in body_lines:
            for m in re.finditer(r"inttoptr\s+i\d+\s+(%\"[^\"]+\"|%[A-Za-z0-9_.$-]+)\s+to\s+ptr", line):
                seeds.add(m.group(1))
            dm = re.match(r'\s*(%("[^"]+"|[^\s=]+))\s*=\s*(?:add|sub|or|xor|and|shl|lshr|ashr)\b[^\n]*', line)
            if dm:
                res = dm.group(1)
                ops = re.findall(r'%("[^"]+"|[A-Za-z0-9_.$-]+)', line[line.index("=") + 1 :])
                defs[res] = [o if o.startswith("%") else "%" + o for o in ops]
        addr_ints = set(seeds)
        changed = True
        while changed:
            changed = False
            for res, ops in defs.items():
                if res in addr_ints:
                    for o in ops:
                        if o not in addr_ints:
                            addr_ints.add(o)
                            changed = True
        return addr_ints

    # --- aggregate-return slot-0 alignment ------------------------------
    def _agg_slot0_type(self, agg_type):
        """First component type of a ``{...}`` aggregate type, or None."""
        t = (agg_type or "").strip()
        if t.startswith("{") and t.endswith("}"):
            parts = split_top_level(t[1:-1])
            if parts:
                return parts[0].strip()
        return None

    def _agg_slot0_uses_ok(self, result_name, orig_ret):
        """Slot-0 type if every non-definition use of ``result_name``
        in the current body is ``extractvalue ..., 0``; otherwise None.
        Zero extract uses (a dead aggregate result) also returns the
        slot type: the aligned scalar call then simply goes unused.
        """
        slot0 = self._agg_slot0_type(orig_ret)
        if slot0 is None:
            return None
        body = getattr(self, "_current_body_lines", []) or []
        tok_re = re.compile(re.escape(result_name) + r"(?![A-Za-z0-9_.$-])")
        def_re = re.compile(
            r"^\s*" + re.escape(result_name) + r"(?![A-Za-z0-9_.$-])\s*=")
        ext_re = re.compile(
            r"extractvalue\s+\{[^}]*\}\s+" + re.escape(result_name)
            + r"(?![A-Za-z0-9_.$-])\s*,\s*(\d+)")
        for line in body:
            if not tok_re.search(line):
                continue
            if def_re.match(line):
                if len(tok_re.findall(line)) > 1:
                    return None  # also used as an operand on its def line
                continue
            em = ext_re.search(line)
            if em and em.group(1) == "0" and len(tok_re.findall(line)) == 1:
                continue
            return None
        return slot0

    def _rewrite_agg_extract(self, line):
        """Rewrite ``%x = extractvalue {..} %agg, 0`` for an aligned
        aggregate result into a conversion of the scalar call result."""
        if not self.agg_slot0_results:
            return line
        m = re.match(
            r'^(\s*)(' + SSA_RE + r')\s*=\s*extractvalue\s+\{[^}]*\}\s+'
            r'(' + SSA_RE + r')\s*,\s*0\s*$', line.rstrip())
        if not m:
            return line
        # group 2/4 are the outer SSA captures (3/5 are SSA_RE inners)
        indent, res_tok, agg_tok = m.group(1), m.group(2), m.group(4)
        entry = self.agg_slot0_results.get(agg_tok)
        if entry is None:
            return line
        fresh_res, new_ret, slot0 = entry
        if new_ret == slot0:
            rhs = f"bitcast {new_ret} {fresh_res} to {slot0}"
        else:
            rhs = conv_rhs(new_ret, slot0, fresh_res)
            if rhs is None:
                return line
        self.stats["agg_slot0_aligned"] += 1
        return f"{indent}{res_tok} = {rhs}"

    # --- call transformation ----------------------------------------------
    def transform_call_line(self, line, addr_int_ssas):
        """Return list of output lines (insertions + rebuilt call)."""
        stripped_meta = strip_all_metadata(line)
        indent_m = re.match(r"^(\s*)", line)
        indent = indent_m.group(1) if indent_m else "  "
        # result / tail / call|invoke
        m = re.match(
            r'^(\s*)(?:(%("[^"]+"|[^\s=]+))\s*=\s*)?(tail\s+|musttail\s+|notail\s+)?(call|invoke)\b(.*)$',
            stripped_meta,
        )
        if not m:
            return [self.generic_line(line, addr_int_ssas)]
        result_name = m.group(2)
        kind = m.group(5)
        rest = m.group(6)
        # callee: direct @name( or indirect %fp(
        cm = re.search(r'@("[^"]+"|[A-Za-z0-9_.$-]+)\s*\(', rest)
        if not cm:
            return [self.generic_line(line, addr_int_ssas)]
        callee_orig = cm.group(1).strip('"')
        if callee_orig == "notdec.register.native_frame.keep":
            self.stats["dropped_native_frame_keep"] += 1
            return []
        plan = self.plans.get(callee_orig)
        if plan is None:
            return [self.generic_line(line, addr_int_ssas)]
        open_idx = rest.index("(", cm.start())
        close_idx = find_matching(rest, open_idx)
        if close_idx < 0:
            return [self.generic_line(line, addr_int_ssas)]
        args_str = rest[open_idx + 1 : close_idx]
        suffix = rest[close_idx + 1 :]
        suffix = strip_attr_groups(strip_all_metadata(suffix)).strip()
        prefix_before = rest[: cm.start()]
        # original return type: remove parenthesised type list if present
        prefix_clean = prefix_before
        pm = prefix_clean.find("(")
        if pm >= 0:
            pc = find_matching(prefix_clean, pm)
            if pc >= 0:
                prefix_clean = prefix_clean[:pm] + prefix_clean[pc + 1 :]
        orig_ret = extract_ret_type(prefix_clean)
        orig_cc_m = re.search(r"\b(fastcc|tailcc|coldcc)\b", prefix_clean)
        orig_cc = orig_cc_m.group(1) if orig_cc_m else None

        insertions = []
        arg_strs = split_top_level(args_str) if args_str.strip() else []
        # SysV-slot binding for an aligned internal callee whose
        # lifted signature keeps only a subset of the GT parameters
        # (leading dead GT params dropped by the lifter, e.g.
        # ``FUN_10740(i32 %RDX.arg, i64 %RCX.arg)`` for GT
        # ``get_permissions(ptr, i32, i32, ptr)``): place each lifted
        # argument at its true GT index (RDX -> 2, RCX -> 3) and pad
        # the skipped positions with 0/null.  Padding a skipped
        # position only becomes an EQ proof when ``apply_fix2`` drops
        # that position as GT-verified dead (``dead_map``); a skipped
        # non-dead parameter still mismatches GT's live argument and
        # verifies NEQ, so no EQ is ever fabricated here.  The mapping
        # is all-or-nothing (``_sysv_wrapper_arg_map``): any lifted
        # parameter without a decodable, distinct, class-matching
        # SysV slot falls back to the positional binding below.
        sysv_map = None
        if (plan.get("aligned") and plan.get("internal")
                and plan.get("gt_sig") and plan.get("lifted_sig")
                and not plan["vararg"] and not plan["lifted_sig"]["vararg"]
                and len(plan["lifted_sig"]["params"]) < len(plan["gt_sig"]["params"])
                and len(arg_strs) == len(plan["lifted_sig"]["params"])
                and not any(a.strip() == "..." for a in arg_strs)):
            sysv_map = _sysv_wrapper_arg_map(
                plan["gt_sig"]["params"], plan["lifted_sig"]["params"])
        new_args = []
        # LLVM intrinsics and notdec userops carry an explicit semantic
        # signature (not a lifter ABI guess), so their fixed integer
        # parameters are authoritative just like aligned GT types
        # (e.g. ``@llvm.umin.i64(i64 ..., i64 8192)`` must keep 8192 an
        # integer, never ptrtoint(@_init)).
        intrinsic_types = (
            plan.get("unadapted_reason") == "intrinsic_or_userop_kept")
        if sysv_map is not None:
            new_args = [f"{ptype} {'null' if ptype == 'ptr' else '0'}"
                        for ptype in plan["param_types"]]
            for lifted_idx, raw_arg in enumerate(arg_strs):
                gt_idx = sysv_map[lifted_idx]
                des_type = plan["param_types"][gt_idx]
                gp = (plan["gt_sig"]["params"][gt_idx]
                      if gt_idx < len(plan["gt_sig"]["params"]) else None)
                signext = bool(gp and "signext" in gp["attrs"])
                new_arg, ins = self._transform_arg(
                    raw_arg, des_type, insertions, signext=signext,
                    gt_typed=True)
                insertions.extend(ins)
                if new_arg is not None:
                    new_args[gt_idx] = new_arg
            self.stats["sysv_callee_binding"] = (
                self.stats.get("sysv_callee_binding", 0) + 1)
        for idx, raw_arg in enumerate([] if sysv_map is not None else arg_strs):
            if idx < len(plan["param_types"]):
                des_type = plan["param_types"][idx]
                # Only an aligned plan carries authoritative GT fixed
                # parameter types; unaligned (level-B fallback,
                # byval/sret/aggregate mismatch, self-call) lifted i64
                # parameters keep their pointer-immediate symbolization.
                # Intrinsic/userop signatures are explicit and stay
                # authoritative even though they are never GT-aligned.
                gt_typed = bool(plan.get("aligned") or intrinsic_types)
                signext = False
                if plan.get("aligned") and plan.get("gt_sig"):
                    gp = plan["gt_sig"]["params"][idx] if idx < len(plan["gt_sig"]["params"]) else None
                    if gp and "signext" in gp["attrs"]:
                        signext = True
            elif plan["vararg"]:
                # Extra vararg argument: adapt to the GT call-site type
                # at this tail ordinal when GT uses it unanimously
                # (e.g. lifted ``i64 3`` vs GT ``i32 3`` for
                # ``@rpl_fcntl(i32, i32, ...)``); otherwise keep the
                # lifted type.  ``_transform_arg`` emits the
                # trunc/zext/inttoptr conversion (or a wrapped
                # constant) as needed.
                tail_types = plan.get("gt_tail_types") or {}
                des_type = tail_types.get(idx - len(plan["param_types"]))
                # A unanimous GT call-site tail type is authoritative.
                gt_typed = des_type is not None
                signext = False
                if des_type is not None:
                    first_tok = split_ws_top(raw_arg.strip())
                    if first_tok and first_tok[0] != des_type:
                        self.stats["vararg_tail_adapted"] += 1
            else:
                # lifted passes more args than the aligned signature:
                # drop extras (stack/register artefacts of the lifter)
                des_type = "DROP"
                gt_typed = False
                signext = False
            new_arg, ins = self._transform_arg(
                raw_arg, des_type, insertions, signext=signext,
                gt_typed=gt_typed)
            insertions.extend(ins)
            if new_arg is not None:
                new_args.append(new_arg)
        # pad missing fixed args for aligned callees (the SysV path
        # above already filled every GT position)
        if (sysv_map is None and plan["aligned"]
                and len(arg_strs) < len(plan["param_types"])):
            for ptype in plan["param_types"][len(arg_strs) :]:
                new_args.append(f"{ptype} {'null' if ptype == 'ptr' else '0'}")

        new_ret = plan["ret"]
        cc_tok = ""
        callee_cc = plan.get("cc") or orig_cc
        if callee_cc in ("fastcc", "tailcc", "coldcc"):
            cc_tok = callee_cc + " "
        type_list = ""
        if plan["vararg"]:
            fixed = ", ".join(plan["param_types"])
            type_list = f" ({fixed + ', ...' if fixed else '...'})"
        call_core = f"{kind} {cc_tok}{new_ret}{type_list} @{plan['decl_name']}({', '.join(new_args)}){(' ' + suffix) if suffix else ''}"
        out = list(insertions)
        if callee_orig != plan["decl_name"]:
            self.stats["callee_renames"] += 1
        # result handling
        if new_ret == "void":
            # GT-aligned void callee: the lifted result (if any) is a
            # dead register artefact (e.g. the i64 result of calling
            # ``i64 (...) @xalloc_die``).  Drop the assignment and let
            # ``build`` replace later uses of the SSA with a zero/null
            # literal; for a noreturn callee those uses are on the
            # unreachable continuation anyway.
            out.append(f"{indent}{call_core}")
            if result_name:
                self.dropped_call_results[result_name] = orig_ret
        elif result_name and new_ret == orig_ret:
            out.append(f"{indent}{result_name} = {call_core}")
        elif result_name:
            # Multi-register aggregate return aligned to a scalar/ptr
            # GT return: the old ``bitcast <scalar> to {..}`` is invalid
            # IR (this is what sent quotearg_colon from level A to B).
            # When every use extracts slot 0 only, keep the scalar
            # result in a fresh SSA and rewrite those extracts in
            # ``generic_line``/the ``build`` post-pass.
            slot0 = None
            if is_aggregate_type(orig_ret):
                cand = self._agg_slot0_uses_ok(result_name, orig_ret)
                if cand is not None and (
                    cand == new_ret
                    or ((new_ret == "ptr" or int_bits(new_ret) is not None)
                        and (cand == "ptr" or int_bits(cand) is not None))
                ):
                    slot0 = cand
            fresh_res = self.fresh("canon.res")
            out.append(f"{indent}{fresh_res} = {call_core}")
            if slot0 is not None:
                self.agg_slot0_results[result_name] = (fresh_res, new_ret, slot0)
            else:
                rhs = conv_rhs(new_ret, orig_ret, fresh_res)
                if rhs is None:
                    out.append(f"{indent}{result_name} = bitcast {new_ret} {fresh_res} to {orig_ret}")
                else:
                    out.append(f"{indent}{result_name} = {rhs}")
        else:
            if new_ret == "void":
                out.append(f"{indent}{call_core}")
            else:
                # A bare non-void call would consume an implicit
                # unnamed slot and break later %0-style numbering.
                fresh_res = self.fresh("canon.res")
                out.append(f"{indent}{fresh_res} = {call_core}")
        return out

    def transform_indirect_call_line(self, line, addr_int_ssas):
        """Canonicalize an indirect call ``call <ret> %fp(<args>)``.

        The lifted callee signature is unknown (the lifter emits
        register-width ``i64`` arguments / an ``i64`` result), so the
        call is rewritten to the unique GT indirect-call signature of
        the pair function (see ``_match_gt_indirect_sig``): arguments
        are adapted with ``_transform_arg`` (``inttoptr`` for
        ``i64 -> ptr``, ``trunc``/``zext``/``sext`` for width changes)
        and the result is adapted back to the lifted return type
        exactly as for direct calls.  When no unique sound match
        exists -- arity mismatch, ambiguity, incompatible types, or a
        live result that a GT ``void`` return would have to fabricate
        -- the line is left untouched via ``generic_line``.  Only
        level A aligns indirect calls; levels B-D keep the generic
        fallback so the A->B->C->D verify ladder still degrades to
        the pre-existing behaviour on any level-A failure.
        """
        if self.level != "A":
            return [self.generic_line(line, addr_int_ssas)]
        stripped_meta = strip_all_metadata(line)
        indent_m = re.match(r"^(\s*)", line)
        indent = indent_m.group(1) if indent_m else "  "
        parsed = self._parse_indirect_call_head(stripped_meta)
        if parsed is None:
            return [self.generic_line(line, addr_int_ssas)]
        result_name = parsed["result_name"]
        orig_ret = parsed["orig_ret"]
        arg_strs = (split_top_level(parsed["args_str"])
                    if parsed["args_str"].strip() else [])
        if any(a.strip() == "..." for a in arg_strs):
            self.stats["indirect_calls_unadapted"] += 1
            return [self.generic_line(line, addr_int_ssas)]
        lifted_arg_types = [self._arg_type_and_signext(a)[0] for a in arg_strs]
        sig = self._match_gt_indirect_sig(
            orig_ret, lifted_arg_types, parsed["orig_cc"])
        if sig is None:
            self.stats["indirect_calls_unadapted"] += 1
            return [self.generic_line(line, addr_int_ssas)]
        new_ret = sig["ret"]
        # ``musttail`` requires the call signature to match the caller
        # exactly; rewriting with dropped arguments or changed
        # return/parameter/vararg types or calling convention would fail
        # the LLVM verifier.
        if parsed["tail"].strip() == "musttail":
            new_cc = parsed["orig_cc"] or sig.get("cc")
            vararg_changes = (
                sig["vararg"] or parsed["type_list_vararg"]
            ) and not (
                sig["vararg"]
                and parsed["type_list_vararg"]
                and parsed["type_list_types"] == sig["param_types"]
            )
            signature_changes = (
                new_ret != orig_ret
                or new_cc != parsed["orig_cc"]
                or len(sig["param_types"]) != len(arg_strs)
                or any(lt != gt for lt, gt in zip(
                    lifted_arg_types, sig["param_types"]))
                or vararg_changes
            )
            if signature_changes:
                self.stats["indirect_calls_unadapted"] += 1
                return [self.generic_line(line, addr_int_ssas)]
        if new_ret == "void" and result_name and not self._indirect_void_drop_ok(
                result_name, sig):
            self.stats["indirect_calls_unadapted"] += 1
            return [self.generic_line(line, addr_int_ssas)]
        insertions = []
        new_args = []
        n_dropped = 0
        for idx, raw_arg in enumerate(arg_strs):
            if idx < len(sig["param_types"]):
                des_type = sig["param_types"][idx]
                signext = (idx < len(sig.get("arg_signext") or ())
                           and bool(sig["arg_signext"][idx]))
            else:
                if sig["vararg"]:
                    self.stats["indirect_calls_unadapted"] += 1
                    return [self.generic_line(line, addr_int_ssas)]
                # Extra lifted args beyond the GT fixed signature are
                # lifter register/stack artefacts: drop them exactly
                # like the direct-call DROP path.
                des_type = "DROP"
                signext = False
                n_dropped += 1
            new_arg, ins = self._transform_arg(
                raw_arg, des_type, insertions, signext=signext,
                gt_typed=True)
            insertions.extend(ins)
            if new_arg is None:
                if des_type == "DROP":
                    continue
                self.stats["indirect_calls_unadapted"] += 1
                return [self.generic_line(line, addr_int_ssas)]
            new_args.append(new_arg)
        cc_tok = ""
        callee_cc = parsed["orig_cc"] or sig.get("cc")
        if callee_cc in ("fastcc", "tailcc", "coldcc"):
            cc_tok = callee_cc + " "
        type_list = ""
        if sig["vararg"]:
            fixed = ", ".join(sig["param_types"])
            type_list = f" ({fixed + ', ...' if fixed else '...'})"
        suffix = parsed["suffix"]
        call_core = (
            f"{parsed['tail']}{parsed['kind']} {cc_tok}{new_ret}{type_list} "
            f"{parsed['callee_token']}({', '.join(new_args)})"
            f"{(' ' + suffix) if suffix else ''}")
        self.stats["indirect_calls_aligned"] += 1
        if n_dropped:
            self.stats["indirect_tail_args_dropped"] += n_dropped
        out = list(insertions)
        if new_ret == "void":
            out.append(f"{indent}{call_core}")
            if result_name:
                self.dropped_call_results[result_name] = orig_ret
        elif result_name and new_ret == orig_ret:
            out.append(f"{indent}{result_name} = {call_core}")
        elif result_name:
            fresh_res = self.fresh("canon.res")
            out.append(f"{indent}{fresh_res} = {call_core}")
            rhs = conv_rhs(new_ret, orig_ret, fresh_res)
            if rhs is None:
                rhs = f"bitcast {new_ret} {fresh_res} to {orig_ret}"
            out.append(f"{indent}{result_name} = {rhs}")
        else:
            # A bare non-void call would consume an implicit unnamed
            # slot and break later %0-style numbering.
            fresh_res = self.fresh("canon.res")
            out.append(f"{indent}{fresh_res} = {call_core}")
        return out

    def _transform_arg(self, raw_arg, des_type, _prior_insertions,
                       signext=False, gt_typed=False):
        """Transform one call argument. Returns (rendered_arg|None, insertions).

        ``gt_typed`` marks ``des_type`` as an authoritative type from
        the GT signature (aligned fixed param, unanimous GT vararg tail
        type, or matched GT indirect-call signature).  Only then does
        an integer destination prove a plain literal is an immediate
        value rather than a pointer.
        """
        insertions = []
        if des_type == "DROP":
            return None, insertions
        toks = split_ws_top(raw_arg.strip())
        if not toks:
            return None, insertions
        cur_type = toks[0]
        rest_toks = toks[1:]
        # strip leading param-attr tokens
        while rest_toks:
            t0 = rest_toks[0]
            base = t0.split("(", 1)[0]
            if t0.startswith(PARAM_ATTR_PREFIXES) or base in PARAM_ATTR_PREFIXES or t0 in (
                "noundef", "nonnull", "zeroext", "signext", "inreg", "nest",
                "returned", "nocapture", "readonly", "writeonly", "immarg",
                "noalias", "dereferenceable_or_null",
            ) or t0.startswith("captures(") or t0.startswith("align "):
                rest_toks = rest_toks[1:]
                continue
            if t0 == "align" and len(rest_toks) > 1:
                rest_toks = rest_toks[2:]
                continue
            break
        value = " ".join(rest_toks).strip()
        # --- symbolic handling ---
        # inttoptr (i64 ADDR to ptr)
        mm = re.fullmatch(r"inttoptr\s*\(\s*i\d+\s+(\d+)\s+to\s+ptr\s*\)", value)
        if mm and self.symbolize_inttoptr_enabled():
            res = self.resolve_address(int(mm.group(1)))
            if res is not None:
                self.register_for_resolved(res)
                self.stats["inttoptr_symbolized"] += 1
                self.count_kind(res, plain=False)
                value = self.ptr_expr(res)
                cur_type = "ptr"
        # plain integer literal that is an address
        # An authoritative GT integer destination proves the literal is
        # an immediate value (openat flags, ioctl request, llvm.umin
        # length, ...), never ptrtoint(@global): those addresses only
        # coincide numerically with small integer constants.  Unaligned
        # calls (level-B fallback, byval/sret/aggregate mismatch,
        # lifted i64 params, undecided vararg tails) keep the original
        # pointer / function-pointer immediate symbolization.
        gt_authoritative_int = (
            gt_typed and des_type is not None
            and int_bits(des_type) is not None)
        if (re.fullmatch(r"-?\d+", value)
                and self.symbolize_plain_enabled()
                and not gt_authoritative_int
                and (des_type == "ptr" or des_type is None
                     or int_bits(des_type) is not None)):
            try:
                ival = int(value)
            except ValueError:
                ival = -1
            if ival > 0:
                res = self.resolve_address(ival)
                if res is not None:
                    self.register_for_resolved(res)
                    self.count_kind(res, plain=True)
                    if des_type == "ptr" or des_type is None:
                        value = self.ptr_expr(res)
                        cur_type = "ptr"
                        if des_type is None:
                            des_type = "ptr"
                    else:
                        value = (
                            f"ptrtoint (ptr {self.ptr_expr(res)} "
                            f"to {des_type})")
                        cur_type = des_type
        # rename FUN_ values inside (function pointers, ptrtoint forms)
        value = self.rename_fun_tokens(value)
        # ptrtoint(@FUN ...) renamed already; @global keep.
        if des_type is None:
            return f"{cur_type} {value}", insertions
        # --- convert cur_type -> des_type ---
        if cur_type == des_type:
            return f"{des_type} {value}", insertions
        if value == "null":
            if des_type == "ptr":
                return "ptr null", insertions
            if int_bits(des_type):
                return f"{des_type} 0", insertions
            return f"{des_type} null", insertions
        if value in ("undef", "poison", "zeroinitializer"):
            return f"{des_type} {value}", insertions
        # Integer XMM slot -> GT float/double parameter: take the low
        # 32/64 bits (trunc when wider), then bitcast to the float type.
        if des_type in _FLOAT_INT_WIDTH and int_bits(cur_type) is not None:
            w = int_bits(cur_type)
            tw = _FLOAT_INT_WIDTH[des_type]
            if w >= tw:
                val = value
                if w > tw:
                    t = self.fresh("canon.cv")
                    insertions.append(
                        f"  {t} = trunc {cur_type} {val} to i{tw}")
                    val = t
                fr = self.fresh("canon.cv")
                insertions.append(
                    f"  {fr} = bitcast i{tw} {val} to {des_type}")
                return f"{des_type} {fr}", insertions
        if re.fullmatch(r"-?\d+", value):
            if des_type == "ptr":
                if value == "0":
                    return "ptr null", insertions
                fr = self.fresh()
                insertions.append(f"  {fr} = inttoptr {cur_type} {value} to ptr")
                return f"ptr {fr}", insertions
            return f"{des_type} {value}", insertions
        # const-expr shortcuts
        pm = re.fullmatch(r"ptrtoint\s*\(\s*ptr\s+(.+?)\s+to\s+i\d+\s*\)", value)
        if pm and des_type == "ptr" and cur_type != "ptr":
            return f"ptr {pm.group(1)}", insertions
        if cur_type == "ptr" and int_bits(des_type) is not None and (
            value.startswith("@") or value.startswith("getelementptr")
        ):
            return f"{des_type} ptrtoint (ptr {value} to {des_type})", insertions
        if value.startswith("%"):
            fr = self.fresh()
            rhs = conv_rhs(cur_type, des_type, value, signext=signext)
            if rhs is None:
                rhs = f"bitcast {cur_type} {value} to {des_type}"
            insertions.append(f"  {rhs}")
            # conv_rhs already contains op+types; need assignment prefix:
            insertions[-1] = f"  {fr} = {insertions[-1].strip()}"
            return f"{des_type} {fr}", insertions
        # const-expr / global with mismatched type: emit conversion via a
        # temporary using the const-expr as operand value.
        fr = self.fresh()
        rhs = conv_rhs(cur_type, des_type, value, signext=signext)
        if rhs is None:
            rhs = f"bitcast {cur_type} {value} to {des_type}"
        insertions.append(f"  {fr} = {rhs}")
        return f"{des_type} {fr}", insertions

    # --- whole-function build ----------------------------------------------
    def build(self, lifted_sig, body_lines, gt_sig):
        self.build_plans(body_lines)
        self.dropped_call_results = {}
        self.agg_slot0_results = {}
        self._current_body_lines = body_lines
        addr_int_ssas = self.compute_addr_int_ssas(body_lines)
        out_body = []
        for line in body_lines:
            # SSA values dropped by void-alignment of an earlier call
            # (see transform_call_line) become zero/null literals here.
            if self.dropped_call_results:
                line = self._replace_dropped_results(line)
            # drop native_frame.keep (also handled inside call transform)
            if "@notdec.register.native_frame.keep" in line and re.search(r"\bcall\b", line):
                self.stats["dropped_native_frame_keep"] += 1
                continue
            if re.search(r"\b(call|invoke)\b", line) and re.search(r"@[A-Za-z0-9_.$-]+\s*\(", line):
                out_body.extend(self.transform_call_line(line, addr_int_ssas))
            elif re.search(r"\b(call|invoke)\b", line) and self.level == "A":
                out_body.extend(self.transform_indirect_call_line(line, addr_int_ssas))
            else:
                out_body.append(self.generic_line(line, addr_int_ssas))
        # Dropped-result uses may textually precede the call (phi in a
        # successor block printed before the call block); replace in
        # the finished body as a post-pass as well.
        if self.dropped_call_results:
            out_body = [self._replace_dropped_results(l) for l in out_body]
        # Same for slot-0 extracts printed before their call line.
        if self.agg_slot0_results:
            out_body = [self._rewrite_agg_extract(l) for l in out_body]
        out_body = self._normalize_i1_global_accesses(out_body)
        self.stats["dropped_void_call_results"] = len(self.dropped_call_results)
        # Emit declarations for external functions referenced directly in
        # non-callee positions (e.g. function pointers passed as call args).
        self._ensure_body_func_decls(out_body)
        # _lifted header
        lifted_params = []
        for p in lifted_sig["params"]:
            nm = p["name"] if p["name"] else self.fresh("lift_arg")
            lifted_params.append(f"{p['type']} {nm}")
        if lifted_sig["vararg"]:
            lifted_params.append("...")
        lifted_header = (
            f"define internal {lifted_sig['ret']} @{self.gt_name}_lifted("
            + ", ".join(lifted_params)
            + ")"
        )
        # wrapper
        wrapper_lines, wrapper_notes = self._build_wrapper(gt_sig, lifted_sig)
        self.stats["wrapper_conversions"] = wrapper_notes
        # module assembly
        lines = []
        lines.append(f"; lifted_canon for {self.gt_name} (level {self.level})")
        lines.append('source_filename = "lifted_canon"')
        if self.cd.lifted_datalayout:
            lines.append(self.cd.lifted_datalayout)
        # triple from gt lines if present (stored via gt_define parse? use known)
        lines.append('target triple = "x86_64-unknown-linux-gnu"')
        lines.append("")
        for t in self.gt_types:
            # only include types actually referenced by copied globals
            lines.append(t)
        if self.gt_types:
            lines.append("")
        for name, def_line in self.needed_globals.items():
            if name in self.needed_decls:
                continue
            lines.append(def_line)
        if self.needed_globals:
            lines.append("")
        for decl_name, decl_line in self.needed_decls.items():
            lines.append(decl_line)
        if self.needed_decls:
            lines.append("")
        lines.append(lifted_header + " {")
        lines.extend(out_body)
        lines.append("}")
        lines.append("")
        lines.extend(wrapper_lines)
        return "\n".join(lines) + "\n"

    def _build_wrapper(self, gt_sig, lifted_sig):
        gt_params = gt_sig["params"]
        lifted_params = lifted_sig["params"]
        notes = []
        lines = []
        cc = ""
        if gt_sig.get("cc") in ("fastcc", "tailcc", "coldcc"):
            cc = gt_sig["cc"] + " "
        param_decls = [f"{p['type']} %gt_arg{i}" for i, p in enumerate(gt_params)]
        lines.append(f"define {cc}{gt_sig['ret']} @{self.gt_name}({', '.join(param_decls)}) {{")
        lines.append("entry:")
        # Bind by SysV register slot when every lifted parameter name
        # decodes to one (dead leading GT params are then skipped, e.g.
        # %RDX.arg -> %gt_arg2); otherwise keep positional binding.
        reg_map = _sysv_wrapper_arg_map(gt_params, lifted_params)
        call_args = []
        for i, lp in enumerate(lifted_params):
            lt = lp["type"]
            gt_idx = reg_map[i] if reg_map is not None else i
            if gt_idx < len(gt_params):
                gt_t = gt_params[gt_idx]["type"]
                src = f"%gt_arg{gt_idx}"
                if reg_map is not None and gt_idx != i:
                    notes.append(f"arg{i}<-gt_arg{gt_idx}")
                if gt_t == lt:
                    call_args.append(f"{lt} {src}")
                elif (gt_t in _FLOAT_INT_WIDTH
                      and int_bits(lt) is not None
                      and int_bits(lt) >= _FLOAT_INT_WIDTH[gt_t]):
                    # GT float/double argument -> lifted integer XMM slot:
                    # bitcast to the low 32/64 bits, then zero-extend if
                    # the lifted parameter is wider (e.g. i128).
                    tw = _FLOAT_INT_WIDTH[gt_t]
                    base_ty = f"i{tw}"
                    f1 = self.fresh("canon.wrap")
                    lines.append(
                        f"  {f1} = bitcast {gt_t} {src} to {base_ty}")
                    val = f1
                    if int_bits(lt) > tw:
                        f2 = self.fresh("canon.wrap")
                        lines.append(
                            f"  {f2} = zext {base_ty} {f1} to {lt}")
                        val = f2
                    call_args.append(f"{lt} {val}")
                    notes.append(f"arg{i}:{gt_t}->{lt}")
                elif re.fullmatch(r"%[A-Za-z0-9_.$-]+", src):
                    fr = self.fresh("canon.wrap")
                    signext = "signext" in gt_params[gt_idx]["attrs"]
                    rhs = conv_rhs(gt_t, lt, src, signext=signext) or f"bitcast {gt_t} {src} to {lt}"
                    lines.append(f"  {fr} = {rhs}")
                    call_args.append(f"{lt} {fr}")
                    notes.append(f"arg{i}:{gt_t}->{lt}")
                else:
                    call_args.append(f"{lt} {src}")
            else:
                call_args.append(f"{lt} {'null' if lt == 'ptr' else '0'}")
                notes.append(f"arg{i}:lifted_extra_{lt}_zero")
        if reg_map is not None:
            dropped_gt = [i for i in range(len(gt_params)) if i not in set(reg_map)]
        else:
            dropped_gt = list(range(len(lifted_params), len(gt_params)))
        for i in dropped_gt:
            notes.append(f"arg{i}:gt_only_{gt_params[i]['type']}_dropped")
        vararg_suffix = ""
        if lifted_sig["vararg"]:
            # GT vararg functions are skipped earlier, so this is a lifted
            # vararg helper: call with explicit type list and no extras.
            fixed = ", ".join(lifted_sig["param_types"])
            vararg_suffix = f" ({fixed}, ...)" if fixed else " (...) "
        call_core = f"call {lifted_sig['ret']}{vararg_suffix} @{self.gt_name}_lifted({', '.join(call_args)})"
        gt_ret, lifted_ret = gt_sig["ret"], lifted_sig["ret"]
        if gt_ret == "void":
            if lifted_ret == "void":
                lines.append(f"  {call_core}")
            else:
                fr = self.fresh("canon.wrap")
                lines.append(f"  {fr} = {call_core}")
                notes.append(f"ret:{lifted_ret}->void_discard")
            lines.append("  ret void")
        elif lifted_ret == "void":
            # Lifted body defines no return value (RAX is dead on this
            # path); the wrapper returns a zero constant of the GT type.
            lines.append(f"  {call_core}")
            zero = "null" if gt_ret == "ptr" else "0"
            if gt_ret in FLOAT_TYPES:
                zero = "0x0000000000000000" if gt_ret in ("double", "fp128", "x86_fp80", "ppc_fp128") else "0"
            lines.append(f"  ret {gt_ret} {zero}")
            notes.append(f"ret:void->{gt_ret}_zero")
        elif gt_ret == lifted_ret:
            lines.append(f"  ret {call_core}" if False else f"  %canon.wrap0 = {call_core}")
            # simpler: assign then ret
            lines[-1] = f"  %canon.wrap0 = {call_core}"
            lines.append(f"  ret {gt_ret} %canon.wrap0")
        else:
            fr = self.fresh("canon.wrap")
            lines.append(f"  {fr} = {call_core}")
            rhs = conv_rhs(lifted_ret, gt_ret, fr) or f"bitcast {lifted_ret} {fr} to {gt_ret}"
            lines.append(f"  {fr}.ret = {rhs}")
            lines.append(f"  ret {gt_ret} {fr}.ret")
            notes.append(f"ret:{lifted_ret}->{gt_ret}")
        lines.append("}")
        return lines, notes

def generate_gt_ll(gt_name, gt_bc, out_path):
    """llvm-extract + strip-debug. Returns (ok, message, cmd_str)."""
    cmd_extract = f"{LLVM_EXTRACT} -func={gt_name} -S --keep-const-init {gt_bc}"
    cmd_strip = f"{OPT} --strip-debug -S"
    proc1 = subprocess.run(
        [LLVM_EXTRACT, f"-func={gt_name}", "-S", "--keep-const-init", gt_bc],
        capture_output=True,
        text=True,
        timeout=300,
    )
    if proc1.returncode != 0:
        return False, (proc1.stderr or "")[:500], cmd_extract
    with tempfile.NamedTemporaryFile("w", suffix=".ll", delete=False) as fh:
        fh.write(proc1.stdout)
        raw_path = fh.name
    try:
        proc2 = subprocess.run(
            [OPT, "--strip-debug", "-S", raw_path, "-o", out_path],
            capture_output=True,
            text=True,
            timeout=300,
        )
        if proc2.returncode != 0:
            return False, (proc2.stderr or "")[:500], f"{cmd_extract} | {cmd_strip}"
        return True, "", f"{cmd_extract} | {cmd_strip} -o gt.ll"
    finally:
        try:
            os.unlink(raw_path)
        except OSError:
            pass

def pair_dir_name(gt_name, occurrence):
    """Directory name for a pair; duplicate GT names (static copies in
    different TUs, e.g. ``to_uchar`` in cut.c and set-fields.c) get a
    ``__2`` suffix for the second occurrence in alignment order."""
    return gt_name if occurrence == 0 else f"{gt_name}__{occurrence + 1}"


# Shim so the integrated v2/v2b/v2c sections can keep their original
# ``cp.<name>`` references.
cp = types.SimpleNamespace(
    CC_TOKENS=CC_TOKENS, NON_TYPE_TOKENS=NON_TYPE_TOKENS,
    CanonContext=CanonContext, CaseData=CaseData,
    find_matching=find_matching, split_top_level=split_top_level,
    split_ws_top=split_ws_top,
)



# --- v2 stage: strip / mem2reg / rodata / demanded-ret ----------

ATTR_WORDS = {
    "noundef", "nonnull", "signext", "zeroext", "noalias", "nocapture",
    "readonly", "writeonly", "readnone", "argmemonly", "inreg", "nest",
    "returned", "immarg", "nofree", "nosync", "willreturn", "nounwind",
    "optnone", "noinline", "norecurse", "uwtable", "mustprogress",
    "sanitize_address", "sanitize_thread", "sanitize_memory",
    "sanitize_hwaddress", "minsize", "optsize", "inlinehint",
}

LINKAGE_VIS_TOKENS = {
    "internal", "private", "weak", "weak_odr", "linkonce", "linkonce_odr",
    "available_externally", "common", "appending", "extern_weak",
    "external", "hidden", "protected", "dso_local", "dso_preemptable",
    "unnamed_addr", "local_unnamed_addr", "dllimport", "dllexport",
}

CC_KEEP = {"fastcc", "tailcc", "coldcc"}

def quote_name(name):
    if re.fullmatch(r"[A-Za-z0-9_.$-]+", name):
        return "@" + name
    return '@"' + name.replace("\\", "\\\\").replace('"', "\\22") + '"'

def parse_header(line):
    """Parse a define/declare line into (kind, name, cc, ret, params, vararg).

    ``params`` is a list of (type, name_or_empty); attribute tokens are
    discarded except ``addrspace(N)`` which is part of the type.
    """
    m = re.search(r'@("(?:[^"]+)"|[A-Za-z0-9_.$-]+)\s*\(', line)
    if not m:
        return None
    kind = "define" if line.lstrip().startswith("define") else "declare"
    name = m.group(1).strip('"')
    open_idx = line.index("(", m.start())
    close_idx = cp.find_matching(line, open_idx)
    if close_idx < 0:
        return None
    prefix = re.sub(r"^\s*(define|declare)\b", "", line[: m.start()])
    toks = cp.split_ws_top(prefix)
    cc = None
    type_toks = []
    for t in toks:
        if t in cp.CC_TOKENS:
            if t in CC_KEEP:
                cc = t
            continue
        base = t.split("(", 1)[0]
        if t in LINKAGE_VIS_TOKENS or t in ATTR_WORDS or base in ATTR_WORDS \
                or base in cp.NON_TYPE_TOKENS or t.startswith("#"):
            continue
        if base == "range":
            continue
        type_toks.append(t)
    ret = " ".join(type_toks) if type_toks else "void"
    # range(...) return attribute may be a separate first token already
    # dropped above (base 'range'); also handle ret tokens glued with it.
    params = []
    vararg = False
    params_str = line[open_idx + 1:close_idx]
    if params_str.strip():
        for part in cp.split_top_level(params_str):
            if part.strip() == "...":
                vararg = True
                continue
            ptoks = cp.split_ws_top(part.strip())
            if not ptoks:
                continue
            ptype = ptoks[0]
            rest = ptoks[1:]
            if rest and rest[0].startswith("addrspace("):
                ptype = ptype + " " + rest[0]
                rest = rest[1:]
            pname = ""
            if rest and rest[-1].startswith("%"):
                pname = rest[-1]
                rest = rest[:-1]
            params.append((ptype, pname))
    return {"kind": kind, "name": name, "cc": cc, "ret": ret,
            "params": params, "vararg": vararg}

def format_header(h, ret_override=None):
    cc = (h["cc"] + " ") if h.get("cc") else ""
    ret = ret_override or h["ret"]
    parts = []
    for ptype, pname in h["params"]:
        if h["kind"] == "define" and pname:
            parts.append(f"{ptype} {pname}")
        else:
            parts.append(ptype)
    if h["vararg"]:
        parts.append("...")
    head = f"{h['kind']} {cc}{ret} {quote_name(h['name'])}({', '.join(parts)})"
    if h["kind"] == "define":
        head += " {"
    return head

META_ATTACH_RE = re.compile(
    rf",?\s*!{_LLVM_META_NAME_PAT}\s+!\d+")

ATTR_GROUP_RE = re.compile(r"\s+#\d+\b")

PAREN_ATTR_RE = re.compile(
    r"\b(captures|dereferenceable_or_null|dereferenceable|range|memory)\([^()]*\)\s*")

def collapse_spaces_outside_string(line):
    out, in_str, pending = [], False, False
    i = 0
    while i < len(line):
        ch = line[i]
        if in_str:
            out.append(ch)
            if ch == "\\" and i + 1 < len(line):
                out.append(line[i + 1])
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            if pending and out:
                out.append(" ")
            pending = False
            in_str = True
            out.append(ch)
        elif ch == " ":
            pending = True
        else:
            if pending and out:
                out.append(" ")
            pending = False
            out.append(ch)
        i += 1
    return "".join(out).rstrip()

def strip_call_attrs(line):
    """Remove parameter/return/function attribute tokens from a call line.

    SSA/global names and string literals are masked first: a callee may
    literally be named e.g. ``@nonnull`` (gnulib), and naive word
    deletion would corrupt it into ``@(``.
    """
    indent_m = re.match(r"^(\s*)", line)
    indent = indent_m.group(1) if indent_m else ""
    masked = []

    def _mask(m):
        masked.append(m.group(0))
        return f"\x01{len(masked) - 1}\x01"

    line = re.sub(r'"(?:\\.|[^"])*"|@[A-Za-z0-9_.$-]+|%("[^"]+"|[A-Za-z0-9_.$-]+)',
                  _mask, line)
    n = 0
    prev = None
    while prev != line:
        prev = line
        line, k = PAREN_ATTR_RE.subn("", line)
        n += k
    # align N param attr (masked values start with \x01)
    line, k = re.subn(r"\balign\s+\d+\b(?=\s+(\x01|-?\d|undef|poison|null|zeroinitializer|true|false))",
                      "", line)
    n += k
    for w in sorted(ATTR_WORDS):
        line, k = re.subn(r"\b" + re.escape(w) + r"\b\s?", "", line)
        n += k
    line, k = ATTR_GROUP_RE.subn("", line)
    n += k
    line = collapse_spaces_outside_string(line)
    for i, orig in enumerate(masked):
        line = line.replace(f"\x01{i}\x01", orig)
    if indent:
        line = indent + line.lstrip()
    return line, n

def strip_text(text):
    """Strip metadata definitions/attachments, strict attributes, volatile,
    ``noalias.scope.decl`` calls and function headers (rebuilt clean).

    Returns (new_text, stats).  This is a purely textual transform; its
    result is always checked with ``opt -passes=verify`` by callers.
    """
    stats = collections.Counter()
    out_lines = []
    for line in text.splitlines():
        if line.startswith("!"):
            stats["metadata_defs_dropped"] += 1
            continue
        if re.match(r"attributes\s+#\d+\s*=", line):
            stats["attr_groups_dropped"] += 1
            continue
        if "@llvm.experimental.noalias.scope.decl" in line or "@llvm.dbg." in line:
            stats["intrinsic_calls_dropped"] += 1
            continue
        # metadata attachments anywhere on the line
        line, k = META_ATTACH_RE.subn("", line)
        if k:
            stats["metadata_attachments_stripped"] += k
        stripped = line.strip()
        if stripped.startswith("define ") or stripped.startswith("declare "):
            h = parse_header(line)
            if h is None:
                out_lines.append(line.rstrip())
                continue
            if h["name"].startswith("llvm.experimental.noalias.scope.decl") \
                    or h["name"].startswith("llvm.dbg."):
                stats["intrinsic_calls_dropped"] += 1
                continue
            out_lines.append(format_header(h))
            stats["headers_rebuilt"] += 1
            continue
        if re.search(r"\b(call|invoke)\b", line):
            line, k = strip_call_attrs(line)
            stats["call_attrs_stripped"] += k
        else:
            line, k = ATTR_GROUP_RE.subn("", line)
            stats["attr_groups_stripped"] += k
        if re.search(r"\b(load|store|atomicrmw|cmpxchg)\b", line):
            line, k = re.subn(r"\bvolatile\s+", "", line)
            if k:
                stats["volatile_stripped"] += k
        # a metadata attachment may have left a trailing comma
        s = line.rstrip()
        if s.endswith(","):
            s = s[:-1].rstrip()
        out_lines.append(s)
    return "\n".join(out_lines) + "\n", dict(stats)

def opt_pass(text, passes, suffix="in"):
    """Run LLVM22 opt ``-passes=<passes> -S`` on in-memory IR text."""
    with tempfile.NamedTemporaryFile("w", suffix=f"_{suffix}.ll", delete=False) as fh:
        fh.write(text)
        path = fh.name
    try:
        r = subprocess.run([OPT, f"-passes={passes}", "-S", path],
                           capture_output=True, text=True, timeout=120)
        if r.returncode != 0:
            return False, "", (r.stderr or "")[:400]
        return True, r.stdout, ""
    except Exception as exc:  # pragma: no cover
        return False, "", repr(exc)
    finally:
        try:
            os.unlink(path)
        except OSError:
            pass

def verify_text(text):
    if text is None:
        return False, "empty"
    if not isinstance(text, str):
        with tempfile.NamedTemporaryFile("w", suffix="_v.ll", delete=False) as fh:
            fh.write(text)
            path = fh.name
        try:
            r = subprocess.run([OPT, "-passes=verify", "-disable-output", path],
                               capture_output=True, text=True, timeout=120)
            msg = ((r.stderr or "") + (r.stdout or "")).strip()
            return r.returncode == 0, msg[:400]
        except Exception as exc:  # pragma: no cover
            return False, repr(exc)
        finally:
            try:
                os.unlink(path)
            except OSError:
                pass
    outcome = _verify_subprocess_cached(text)
    if isinstance(outcome, _VerifySubprocessFailure):
        return False, repr(outcome.exc)
    returncode, stderr, stdout = outcome
    msg = ((stderr or "") + (stdout or "")).strip()
    return returncode == 0, msg[:400]

def collect_bc_paths(manifest):
    build_dir = manifest.get("build_dir", "")
    paths = set()
    for tu in manifest.get("tus", []):
        if tu.get("gt_bc"):
            paths.add(os.path.join(build_dir, tu["gt_bc"]))
    for o in manifest.get("direct_objects", []):
        if o.get("gt_bc"):
            paths.add(os.path.join(build_dir, o["gt_bc"]))
    for arc in manifest.get("archives", {}).values():
        for mem in arc.get("members", []):
            if mem.get("gt_bc"):
                paths.add(os.path.join(build_dir, mem["gt_bc"]))
    return sorted(p for p in paths if os.path.exists(p))

def llvm_dis(path):
    out = align_mod.bc_disassembly(path, LLVM_DIS, timeout=120)
    return out if out is not None else ""

def split_functions(text):
    """Yield (name_or_None, [body_lines]) for each define; lines outside
    any define are yielded with name None (globals/declares)."""
    cur_name, cur_body = None, []
    outside = []
    for line in text.splitlines():
        if cur_name is None and line.startswith("define "):
            m = re.search(r'@("(?:[^"]+)"|[A-Za-z0-9_.$-]+)\s*\(', line)
            cur_name = m.group(1).strip('"') if m else "?"
            cur_body = [line]
            continue
        if cur_name is not None:
            cur_body.append(line)
            if line == "}":
                yield cur_name, cur_body
                cur_name, cur_body = None, []
            continue
        outside.append(line)
    if outside:
        yield None, outside
    if cur_name is not None:
        yield cur_name, cur_body

_SSA_TOKEN_FULL_RE = re.compile(
    r'^(?:%"(?:\\.|[^"\\])+"|%[A-Za-z0-9_.$-]+)$')
_MEM_ORDERING_TOKENS = {
    "unordered", "monotonic", "acquire", "release", "acq_rel", "seq_cst",
}


def _ssa_tokens(text):
    """Return all SSA operand tokens (with leading ``%``) in ``text``."""
    return ["%" + m.group(1) for m in re.finditer(SSA_RE, text or "")]


def _mem_type_and_mods(seg0):
    """Strip leading ``volatile``/``atomic`` from a memory operand segment.

    Returns ``(mods, type_token, tokens_after_type)`` so a store's
    stored-value expression or a load's type can be taken from the
    real type token instead of a modifier keyword.
    """
    toks = split_ws_top((seg0 or "").strip())
    mods = set()
    i = 0
    while i < len(toks) and toks[i] in ("volatile", "atomic"):
        mods.add(toks[i])
        i += 1
    if i >= len(toks):
        return mods, None, []
    return mods, toks[i], toks[i + 1:]


def _parse_mem_instruction(line):
    """Parse one ``load``/``store`` IR line into its operands.

    Handles ``volatile`` / ``atomic`` modifiers (in any emitted order),
    ``syncscope("...")`` and ordering clauses, and returns a dict with
    ``kind``, ``result``, ``type``, ``width``, ``mods``,
    ``value_ssas``, ``ptr_ssas`` and ``ptr_direct``.  ``ptr_direct``
    is the pointer operand only when it is a bare SSA token (no GEP/
    cast/address-space expression), else ``None``.
    """
    core = strip_comment(line).strip()
    load_m = re.match(
        r'^(%("[^"]+"|[^\s=]+))\s*=\s*load\b(.*)$', core)
    if load_m:
        kind = "load"
        result = load_m.group(1)
        rest = load_m.group(3)
    else:
        store_m = re.match(r'^store\b(.*)$', core)
        if not store_m:
            return None
        kind = "store"
        result = None
        rest = store_m.group(1)
    segs = split_top_level(rest)
    if not segs:
        return None
    mods, typ, val_toks = _mem_type_and_mods(segs[0])
    if typ is None:
        return None
    value_ssas = _ssa_tokens(" ".join(val_toks)) if kind == "store" else []
    ptr_ssas = []
    ptr_direct = None
    if len(segs) >= 2:
        ptoks = split_ws_top(segs[1].strip())
        pidx = None
        for j, tok in enumerate(ptoks):
            if tok == "ptr":
                pidx = j
                break
        after = ptoks[pidx + 1:] if pidx is not None else ptoks
        ptr_ssas = _ssa_tokens(" ".join(after))
        if after and _SSA_TOKEN_FULL_RE.match(after[0]):
            if all(t in _MEM_ORDERING_TOKENS or t.startswith("syncscope(")
                   for t in after[1:]):
                ptr_direct = after[0]
    return {
        "kind": kind,
        "result": result,
        "type": typ,
        "width": _ssa_def_width_from_type(typ),
        "mods": mods,
        "value_ssas": value_ssas,
        "ptr_ssas": ptr_ssas,
        "ptr_direct": ptr_direct,
    }


_FIXED_INT_VECTOR_TYPE_RE = re.compile(r"<\s*(\d+)\s*x\s*i(\d+)\s*>")
_INT_CONST_RE = re.compile(r"-?(?:0[xX][0-9a-fA-F]+|\d+)")
_BIN_OP_NAMES = {
    "add", "sub", "mul", "and", "or", "xor", "shl", "lshr", "ashr",
    "udiv", "sdiv", "urem", "srem", "fadd", "fsub", "fmul", "fdiv",
}
_BIN_OP_FLAGS = {
    "nuw", "nsw", "exact", "disjoint", "nneg",
    "fast", "nnan", "ninf", "nsz", "arcp", "contract", "afn", "reassoc",
}
_FAST_MATH_FLAGS = {
    "fast", "nnan", "ninf", "nsz", "arcp", "contract", "afn", "reassoc",
}


def _fixed_vector_elem_width(type_token):
    """Element width ``W`` of a fixed integer vector type ``<N x iW>``.

    Only fixed integer vectors are recognised; scalable vectors
    (``<vscale x ...>``), pointer/float vectors and malformed tokens
    return ``None`` so callers keep the conservative unknown-width path.
    """
    m = _FIXED_INT_VECTOR_TYPE_RE.fullmatch((type_token or "").strip())
    if not m:
        return None
    n, w = int(m.group(1)), int(m.group(2))
    if n <= 0 or w <= 0:
        return None
    return w


def _ssa_def_width_from_type(type_token):
    """Demand-mask width for a scalar integer or fixed integer vector type.

    For a fixed vector ``<N x iW>`` demand masks are per-element (the
    lane union is folded into the mask), so its width is ``W``.
    """
    w = int_bits(type_token)
    if w is not None:
        return w
    return _fixed_vector_elem_width(type_token)


def _type_after_to(rhs):
    matches = list(re.finditer(
        r"\bto\s+(<[^>]+>|i\d+|ptr|void|half|bfloat|float|double|fp128|"
        r"x86_fp80|ppc_fp128)(?=\s|$|[,)\]])", rhs or ""))
    return matches[-1].group(1) if matches else None


def _parse_int_const_literal(text):
    text = (text or "").strip()
    if text == "true":
        return 1
    if text == "false":
        return 0
    if not _INT_CONST_RE.fullmatch(text):
        return None
    neg = text.startswith("-")
    body = text[1:] if neg else text
    try:
        val = int(body, 16) if body.lower().startswith("0x") else int(body, 10)
    except ValueError:
        return None
    return -val if neg else val


def _split_typed_binary_operands(rhs, opname):
    """Return ``(type_token, [operand1, operand2])`` for a binary op RHS.

    Trailing metadata attachments are ignored; top-level commas inside
    fixed-vector integer constants are protected by angle depth.
    """
    clean = strip_all_metadata(rhs or "").strip()
    m = re.match(r"^\s*" + re.escape(opname) + r"\b\s*(.*)$", clean, re.S)
    if not m:
        return None, []
    rest = m.group(1)
    while True:
        fm = re.match(r"^\s*(?:nuw|nsw|exact|disjoint)\s+", rest)
        if not fm:
            break
        rest = rest[fm.end():]
    segs = split_top_level(rest)
    if len(segs) != 2:
        return None, []
    toks0 = split_ws_top(segs[0].strip())
    if not toks0:
        return None, []
    typ = toks0[0]
    val1 = " ".join(toks0[1:]).strip()
    val2 = segs[1].strip()
    if not val1 or not val2:
        return typ, []
    return typ, [val1, val2]


def _fixed_vector_const_mask(expr, elem_w):
    """Conservative union lane mask of a fixed-vector constant operand.

    Returns ``None`` when ``expr`` is an SSA value (no constant mask),
    a per-lane OR mask when every lane is an integer constant (or
    ``zeroinitializer``), and the full element mask ``(1 << W) - 1``
    whenever any lane is ``undef``/``poison``/a symbolic expression or
    the constant is otherwise not a recognised integer vector literal.
    """
    e = (expr or "").strip()
    if not e or _SSA_TOKEN_FULL_RE.match(e):
        return None
    full = (1 << elem_w) - 1 if elem_w and elem_w > 0 else (1 << 64) - 1
    if e in ("undef", "poison"):
        return full
    if e == "zeroinitializer":
        return 0
    sm = re.fullmatch(r"splat\s*\(\s*(i\d+)\s+(.+?)\s*\)", e, re.S)
    if sm:
        if int(sm.group(1)[1:]) != elem_w:
            return full
        val = _parse_int_const_literal(sm.group(2))
        if val is None:
            return full
        return val & full
    if e.startswith("<") and e.endswith(">"):
        inner = e[1:-1].strip()
        if not inner:
            return full
        union = 0
        for lane in split_top_level(inner):
            lane = lane.strip()
            if not lane:
                return full
            ltoks = split_ws_top(lane)
            val = None
            if len(ltoks) == 2 and re.fullmatch(r"i\d+", ltoks[0]):
                if int(ltoks[0][1:]) != elem_w:
                    return full
                val = _parse_int_const_literal(ltoks[1])
            elif len(ltoks) == 1:
                val = _parse_int_const_literal(ltoks[0])
            if val is None:
                return full
            union |= val & full
        return union
    # Unrecognised constant expression (symbolic expression, cast expr,
    # scalar constant, ...) -- stay conservative.
    return full


def _split_instr_operands(rhs, opname):
    """Split an instruction RHS into top-level typed operand segments."""
    clean = strip_all_metadata(rhs or "").strip()
    m = re.match(r"^\s*" + re.escape(opname) + r"\b\s*(.*)$", clean, re.S)
    if not m:
        return []
    rest = m.group(1).strip()
    return split_top_level(rest) if rest else []


def _operand_leading_type(seg):
    toks = split_ws_top((seg or "").strip())
    if not toks:
        return None
    t = toks[0]
    if (t == "ptr" or t == "void" or t in FLOAT_TYPES
            or int_bits(t) is not None or t.startswith("<")):
        return t
    return None


def _operand_value_text(seg):
    typ = _operand_leading_type(seg)
    seg = (seg or "").strip()
    if typ is None:
        return seg
    toks = split_ws_top(seg)
    return " ".join(toks[1:]).strip() if len(toks) > 1 else ""


def _operand_value_is_int_const(seg):
    val = _operand_value_text(seg)
    return bool(val) and _parse_int_const_literal(val) is not None


def _operand_full_mask_from_type(seg):
    typ = _operand_leading_type(seg)
    if typ is None:
        return None
    w = _ssa_def_width_from_type(typ)
    if w is None or w <= 0:
        return None
    return (1 << w) - 1


def _rhs_has_vector_type(rhs):
    return bool(re.search(r"<\s*(?:vscale\s*x\s*)?\d+\s*x\s*", rhs or ""))


def ssa_width_from_def(rhs):
    """Bit width of the SSA defined by an RHS expression, or None (ptr).

    Fixed integer vectors ``<N x iW>`` report their element width ``W``
    because demanded-bit masks are per element (lane unions are folded
    into that mask).  Scalable vectors remain ``None`` so ``full_mask``
    keeps the conservative 64-bit fallback.
    """
    rhs = (rhs or "").strip()
    toks = split_ws_top(rhs)
    op = toks[0] if toks else ""
    if op in _BIN_OP_NAMES:
        i = 1
        while i < len(toks) and toks[i] in _BIN_OP_FLAGS:
            i += 1
        if i < len(toks):
            return _ssa_def_width_from_type(toks[i])
        return None
    if op in ("trunc", "zext", "sext", "fptrunc", "fpext", "ptrtoint",
              "inttoptr", "bitcast", "addrspacecast"):
        return _ssa_def_width_from_type(_type_after_to(rhs))
    if op == "freeze":
        return _ssa_def_width_from_type(toks[1]) if len(toks) > 1 else None
    if op == "phi":
        return _ssa_def_width_from_type(toks[1]) if len(toks) > 1 else None
    if op == "select":
        clean = strip_all_metadata(rhs)
        rest = re.sub(r"^select\b\s*", "", clean).strip()
        segs = split_top_level(rest)
        if len(segs) >= 2:
            stoks = split_ws_top(segs[1])
            j = 0
            while j < len(stoks) and stoks[j] in _FAST_MATH_FLAGS:
                j += 1
            if j < len(stoks):
                return _ssa_def_width_from_type(stoks[j])
        sm = re.match(r"select\s+i1\s+[^,]+,\s*(i\d+|ptr)", rhs)
        return int_bits(sm.group(1)) if sm else None
    if op in ("icmp", "fcmp"):
        return 1
    if op == "load":
        segs = split_top_level(rhs[len("load"):].strip())
        if segs:
            _mods, typ, _rest = _mem_type_and_mods(segs[0])
            return _ssa_def_width_from_type(typ)
        return None
    if "call " in rhs or rhs.startswith("call") or " invoke" in rhs:
        # ret type: token before callee / for indirect calls the type list
        cm = re.search(r"@([A-Za-z0-9_.$-]+)\s*\(", rhs)
        if cm:
            prefix = rhs[:cm.start()]
            prefix = re.sub(r"^\S+\s+(?:tail\s+|musttail\s+|notail\s+)?call\b", "", prefix)
            call_toks = [t for t in cp.split_ws_top(prefix)
                         if t not in cp.CC_TOKENS and t.split("(", 1)[0] not in cp.NON_TYPE_TOKENS
                         and not t.startswith("#")]
            if call_toks:
                return _ssa_def_width_from_type(call_toks[-1])
        return None
    if op in ("insertelement", "shufflevector", "extractelement"):
        segs = _split_instr_operands(rhs, op)
        if segs:
            vec_w = _fixed_vector_elem_width(_operand_leading_type(segs[0]))
            if vec_w is not None:
                return vec_w
            # Fallback for malformed/hand-written operands: parse the
            # leading vector type token directly.
            tm = re.match(r"<[^>]+>", rhs[len(op):].strip())
            if tm:
                return _fixed_vector_elem_width(tm.group(0))
        return None
    if op == "alloca":
        return None
    if op == "getelementptr":
        return None
    if op == "extractvalue":
        return None
    return None

def _trace_single_store_allocas(body_lines, allow_multi_store=False):
    """Trace non-escaping local ``alloca`` slots.

    Returns ``(load_src, qualified_slots, load_widths)`` where
    ``load_src`` maps each load-result SSA of a qualified slot to the
    list of SSAs stored into that slot, ``qualified_slots`` is the set
    of qualifying slot SSA tokens, and ``load_widths`` maps the load
    result to its integer access width (``None`` for ``ptr``/unknown
    width).  A slot qualifies only when every mention is its ``alloca``
    definition, a ``load`` from it, or a ``store`` to it (debug/lifetime
    mentions are ignored) and all accesses agree on a single real type
    after stripping ``volatile``/``atomic`` modifiers; by default
    (``allow_multi_store=False``) exactly one store is required, while
    ``allow_multi_store=True`` (used by the transitive demanded-return
    model) accepts several stores and propagates a load's demand to
    every stored SSA conservatively.  Any escape -- passed to a call,
    stored to memory, GEP'd, cast, ``ptrtoint``'d, used by a
    phi/select/other instruction, or a mismatched access type --
    disqualifies the slot, and the caller keeps the conservative
    full-width demand for its stored value.
    """
    slots = []
    for line in body_lines:
        m = re.match(r'\s*(%("[^"]+"|[^\s=]+))\s*=\s*(.+)$', strip_comment(line))
        if m and m.group(3).strip().startswith("alloca"):
            if m.group(1) not in slots:
                slots.append(m.group(1))
    load_src = {}
    load_widths = {}
    qualified = set()
    for slot in slots:
        slot_pat = re.compile(re.escape(slot) + r"(?![A-Za-z0-9_.$-])")
        stores = []
        loads = []
        types = set()
        ok = True
        for raw_line in body_lines:
            line = strip_comment(raw_line)
            if not slot_pat.search(line):
                continue
            s = line.strip()
            if (s.startswith("#dbg") or "@llvm.dbg." in line
                    or "@llvm.lifetime." in line):
                continue
            dm = re.match(r'\s*(%("[^"]+"|[^\s=]+))\s*=\s*(.+)$', line)
            # the alloca definition itself (single mention)
            if (dm and dm.group(1) == slot
                    and len(slot_pat.findall(line)) == 1
                    and dm.group(3).strip().startswith("alloca")):
                continue
            # stores to / loads from the slot with a bare pointer operand
            if re.match(r'^store\b', s) and len(slot_pat.findall(line)) == 1:
                parsed = _parse_mem_instruction(line)
                if parsed is None or parsed["kind"] != "store":
                    ok = False
                    break
                if parsed["ptr_direct"] != slot:
                    ok = False
                    break
                types.add(parsed["type"])
                stores.append(parsed["value_ssas"])
                continue
            if (dm and len(slot_pat.findall(line)) == 1
                    and dm.group(3).strip().startswith("load")):
                parsed = _parse_mem_instruction(line)
                if parsed is None or parsed["kind"] != "load":
                    ok = False
                    break
                if parsed["ptr_direct"] != slot:
                    ok = False
                    break
                types.add(parsed["type"])
                loads.append((parsed["result"] or dm.group(1),
                              parsed["width"]))
                continue
            ok = False
            break
        if not ok or len(types) != 1 or None in types:
            continue
        if allow_multi_store:
            qualified_slot = len(stores) >= 1
        else:
            qualified_slot = len(stores) == 1
        if qualified_slot:
            qualified.add(slot)
            stored_ssas = list(dict.fromkeys(
                v for vals in stores for v in vals))
            if stored_ssas:
                for loaded, lw in loads:
                    load_src[loaded] = list(dict.fromkeys(stored_ssas))
                    load_widths[loaded] = lw
    return load_src, qualified, load_widths


def demanded_bits_in_function(body_lines, tracked_results,
                              callee_param_widths=None,
                              ret_demand_mask=None):
    """Backward demanded-bits fixpoint for one GT function body.

    ``tracked_results``: {result_ssa: width_bits} for calls to pair
    functions.  Returns {result_ssa: demanded_mask}.
    Propagation rules (conservative unless noted): trunc narrows the
    mask; and-with-constant masks it; add/sub/mul/or/xor propagate it
    unchanged (low bits of the result depend only on low bits of the
    operands); shifts shift it; phi/select/freeze/bitcast propagate;
    zext/sext demand the full source width; icmp demands full operand
    width; ret/store/call-arg/switch/br terminals demand full width.

    ``callee_param_widths`` (optional ``{callee: {arg_idx: width}}``)
    narrows a direct-call argument terminal to the callee parameter's
    proven demanded width instead of the full argument width; a
    missing callee/index keeps the full demand.  Single-store
    non-escaping local ``alloca`` slots (``_trace_single_store_allocas``,
    the O0 spill shape) propagate a load's demand to the stored SSA
    instead of the store terminal demanding the full width.

    ``ret_demand_mask`` (optional) overrides the terminal demand of
    ``ret`` instructions: ``0`` makes ``ret`` inject no demand at all
    (the function's return value is unobserved), while a positive mask
    injects exactly those bits on the returned SSA (capped by its
    width).  ``None`` keeps the historical conservative behaviour of
    demanding every returned SSA's full width.
    """
    def_infos = {}   # result ssa -> (op, rhs, [operand ssas])
    mem_by_idx = {}  # line index -> parsed load/store dict
    widths = dict(tracked_results)
    for idx, raw_line in enumerate(body_lines):
        core = strip_comment(raw_line)
        m = re.match(r'\s*(%("[^"]+"|[^\s=]+))\s*=\s*(.+)$', core)
        if m:
            result = m.group(1)
            rhs = m.group(3).strip()
            op = rhs.split()[0] if rhs.split() else ""
            if op in ("tail", "musttail", "notail"):
                parts = rhs.split()
                op = parts[1] if len(parts) > 1 else op
            operands = _ssa_tokens(rhs)
            def_infos[result] = (op, rhs, operands)
            if result not in widths:
                w = ssa_width_from_def(rhs)
                if w:
                    widths[result] = w
        s = core.strip()
        if re.match(r'^store\b', s) or (
                m and m.group(3).strip().startswith("load")):
            mem_by_idx[idx] = _parse_mem_instruction(core)

    alloca_load_src, alloca_qualified, alloca_load_widths = \
        _trace_single_store_allocas(
            body_lines, allow_multi_store=(ret_demand_mask is not None))

    def full_mask(ssa):
        w = widths.get(ssa)
        if not w or w <= 0:
            # Pointer/unknown width: never return None (which would
            # silently inject zero demand and claim the value dead).
            w = 64
        return (1 << w) - 1

    def const_after_comma(rhs):
        m = re.search(r",\s*(-?\d+)\s*(?:,|$)", rhs)
        return int(m.group(1)) if m else None

    demand = collections.defaultdict(int)

    def add_demand(ssa, mask):
        if not mask:
            return False
        new = demand[ssa] | mask
        if new != demand[ssa]:
            demand[ssa] = new
            return True
        return False

    for _pass in range(40):
        changed = False
        for idx, raw_line in enumerate(body_lines):
            core = strip_comment(raw_line)
            s = core.strip()
            parsed_mem = mem_by_idx.get(idx)
            # ---- load address is an observable sink when it reads a
            # non-alloca pointer or is volatile/atomic ----
            if parsed_mem is not None and parsed_mem["kind"] == "load":
                qslot = (parsed_mem["ptr_direct"] is not None
                         and parsed_mem["ptr_direct"] in alloca_qualified)
                if not qslot or parsed_mem["mods"]:
                    for ssa in parsed_mem["ptr_ssas"]:
                        if add_demand(ssa, full_mask(ssa)):
                            changed = True
            elif parsed_mem is None and re.match(
                    r'^(%("[^"]+"|[^\s=]+))\s*=\s*load\b', s):
                rhs = s.split("=", 1)[1] if "=" in s else s
                for ssa in _ssa_tokens(rhs):
                    if add_demand(ssa, full_mask(ssa)):
                        changed = True
            # ---- terminals: full demand ----
            if s.startswith("ret "):
                if ret_demand_mask == 0:
                    continue
                for ssa in _ssa_tokens(s[len("ret"):]):
                    fm = full_mask(ssa)
                    if ret_demand_mask is not None:
                        rmask = ret_demand_mask & fm
                        if rmask and add_demand(ssa, rmask):
                            changed = True
                        continue
                    if fm and add_demand(ssa, fm):
                        changed = True
                continue
            if re.match(r"^store\b", s):
                # A store into a qualified non-escaping alloca slot
                # does not demand the stored value or the (local)
                # address directly: the slot's load(s) propagate their
                # demand to it below.  Any other store -- escaping
                # slot or plain memory -- is a full-width terminal for
                # both the stored value and the target-address SSAs.
                if parsed_mem is None or parsed_mem["kind"] != "store":
                    for ssa in _ssa_tokens(s):
                        if add_demand(ssa, full_mask(ssa)):
                            changed = True
                    continue
                qslot = (parsed_mem["ptr_direct"] is not None
                         and parsed_mem["ptr_direct"] in alloca_qualified)
                if qslot:
                    continue
                for ssa in parsed_mem["value_ssas"]:
                    if add_demand(ssa, full_mask(ssa)):
                        changed = True
                for ssa in parsed_mem["ptr_ssas"]:
                    if add_demand(ssa, full_mask(ssa)):
                        changed = True
                continue
            if s.startswith("switch "):
                rest = s[len("switch"):].strip()
                segs = split_top_level(rest)
                cond = segs[0] if segs else rest
                for ssa in _ssa_tokens(cond):
                    if add_demand(ssa, full_mask(ssa)):
                        changed = True
                continue
            if re.match(r"br\s+i1\s+", s):
                rest = s[len("br"):].strip()
                segs = split_top_level(rest)
                cond = segs[0] if segs else rest
                for ssa in _ssa_tokens(cond):
                    if add_demand(ssa, full_mask(ssa)):
                        changed = True
                continue
            cm = re.search(r"\b(?:call|invoke)\b(.*)$", s)
            if cm:
                rest = cm.group(1)
                # Inline asm is never a direct ``@callee`` call even if
                # its template mentions a symbol; all of its SSA
                # operands are directly observable sinks.
                head = rest.split('"', 1)[0]
                is_inline_asm = re.search(
                    r"(?<![@%A-Za-z0-9_.$-])asm\b", head) is not None
                callee = (None if is_inline_asm
                          else re.search(
                              r'@(?:"((?:\\.|[^"\\])*)"|([A-Za-z0-9_.$-]+))\s*\(',
                              head))
                if callee:
                    callee_name = (callee.group(1) if callee.group(1)
                                   is not None else callee.group(2))
                    oi = rest.rfind("(", callee.start(), callee.end())
                    ci = cp.find_matching(rest, oi)
                    if oi >= 0 and ci > oi:
                        for ai, arg in enumerate(cp.split_top_level(rest[oi + 1:ci])):
                            arg = arg.strip()
                            if not arg or arg == "...":
                                continue
                            arg_ssas = _ssa_tokens(arg)
                            if not arg_ssas:
                                continue
                            atoks = cp.split_ws_top(arg)
                            aw = int_bits(atoks[0]) if atoks else None
                            direct = None
                            if atoks and _SSA_TOKEN_FULL_RE.match(atoks[-1]):
                                direct = atoks[-1]
                            if direct is not None and len(arg_ssas) == 1:
                                ssa = direct
                                if ssa not in widths and aw:
                                    widths[ssa] = aw
                                cw = None
                                if callee_param_widths:
                                    _cmap = callee_param_widths.get(callee_name)
                                    if _cmap is not None:
                                        cw = _cmap.get(ai)
                                if cw is not None:
                                    # GT-proven callee param width: the
                                    # argument's bits at/above cw are
                                    # unobservable through this call.
                                    eff = min(cw, aw) if aw else cw
                                    cmask = (1 << eff) - 1 if eff and eff > 0 else 0
                                    if cmask and add_demand(ssa, cmask):
                                        changed = True
                                    continue
                                fm = full_mask(ssa)
                                if fm and add_demand(ssa, fm):
                                    changed = True
                            else:
                                # Expression argument: every SSA operand
                                # is an observable sink.
                                for ssa in dict.fromkeys(arg_ssas):
                                    if add_demand(ssa, full_mask(ssa)):
                                        changed = True
                    continue
                # Indirect call / inline asm: every SSA operand of the
                # call expression (callee pointer and arguments) is an
                # observable sink.
                for ssa in dict.fromkeys(_ssa_tokens(rest)):
                    if add_demand(ssa, full_mask(ssa)):
                        changed = True
                continue
            # ---- result -> operand propagation ----
            m = re.match(r'\s*(%("[^"]+"|[^\s=]+))\s*=\s*(.+)$', core)
            if not m:
                continue
            result = m.group(1)
            if result not in def_infos:
                continue
            op, rhs, operands = def_infos[result]
            dres = demand.get(result, 0)
            if op == "load" and result in alloca_load_src:
                # Qualified non-escaping local alloca: the load's
                # demand flows to every stored SSA.  Unknown-width
                # slots (ptr etc.) or a load demand that cannot be
                # determined conservatively pass the full width.
                lw = alloca_load_widths.get(result)
                if lw is None:
                    lmask = (1 << 64) - 1
                elif result not in widths or widths.get(result) is None:
                    lmask = (1 << lw) - 1
                else:
                    lmask = dres
                if lmask:
                    for src_ssa in alloca_load_src.get(result, ()):
                        if add_demand(src_ssa, lmask):
                            changed = True
                continue
            if not dres:
                continue
            if op == "trunc":
                k_w = _ssa_def_width_from_type(_type_after_to(rhs))
                if k_w is not None and k_w > 0:
                    kmask = (1 << k_w) - 1
                    for o in operands:
                        if add_demand(o, dres & kmask):
                            changed = True
                else:
                    # Unknown/scalable result width: never drop observed
                    # demand; pass the full source width conservatively.
                    for o in operands:
                        fm = full_mask(o)
                        if fm and add_demand(o, fm):
                            changed = True
            elif op in ("zext", "sext"):
                for o in operands:
                    fm = full_mask(o)
                    if fm and add_demand(o, fm):
                        changed = True
            elif op in ("add", "sub", "mul", "or", "xor"):
                for o in operands:
                    if add_demand(o, dres):
                        changed = True
            elif op == "and":
                clean_rhs = strip_all_metadata(rhs)
                type_tok, and_vals = _split_typed_binary_operands(rhs, "and")
                vec_w = (_fixed_vector_elem_width(type_tok)
                         if type_tok is not None else None)
                is_vector_rhs = (
                    _rhs_has_vector_type(clean_rhs)
                    or vec_w is not None
                    or (type_tok is not None
                        and type_tok.lstrip().startswith("<")))
                if is_vector_rhs:
                    # Once any operand involves a vector type, never
                    # fall through to the scalar constant regexes: an
                    # unparsed vector literal could otherwise match a
                    # lane constant (e.g. ``i32 255,`` -> 0xff) and
                    # silently drop high demanded bits.
                    if vec_w is not None and len(and_vals) == 2:
                        const_masks = []
                        parse_failed = False
                        for val in and_vals:
                            if not (val or "").strip():
                                parse_failed = True
                                break
                            cm = _fixed_vector_const_mask(val, vec_w)
                            if cm is not None:
                                const_masks.append(cm)
                        if parse_failed:
                            mask = dres
                        elif const_masks:
                            union = 0
                            for cm in const_masks:
                                union |= cm
                            mask = dres & union
                        else:
                            mask = dres
                    else:
                        # Failed split, scalable or non-integer vector:
                        # keep conservative.
                        mask = dres
                else:
                    cval = const_after_comma(rhs)
                    # constant may also be the first operand: 'and i32 255, %x'
                    first_const = re.search(
                        r"and\s+(?:\S+\s+)*?(i\d+)\s+(-?\d+)\s*,", rhs)
                    mask = dres
                    if cval is not None:
                        mask = dres & (cval & ((1 << 256) - 1))
                    elif first_const:
                        mask = dres & int(first_const.group(2))
                for o in operands:
                    if add_demand(o, mask):
                        changed = True
            elif op in ("insertelement", "shufflevector", "extractelement"):
                segs = _split_instr_operands(rhs, op)
                vec_w = None
                if segs:
                    vec_w = _fixed_vector_elem_width(
                        _operand_leading_type(segs[0]))
                if op == "insertelement" and len(segs) == 3 and vec_w is not None:
                    # Conservative union: both the incoming vector and
                    # the inserted scalar can contribute any observed
                    # result element bit; propagate dres to both.
                    for seg in (segs[0], segs[1]):
                        for o in _ssa_tokens(seg):
                            if add_demand(o, dres):
                                changed = True
                    idx_mask = _operand_full_mask_from_type(segs[2])
                    for o in _ssa_tokens(segs[2]):
                        im = (idx_mask if idx_mask is not None
                              else full_mask(o))
                        if im and add_demand(o, im):
                            changed = True
                elif op == "shufflevector" and len(segs) == 3 and vec_w is not None:
                    # Any result lane may come from either input vector;
                    # demand all observed element bits on both.
                    for seg in (segs[0], segs[1]):
                        for o in _ssa_tokens(seg):
                            if add_demand(o, dres):
                                changed = True
                    idx_mask = _operand_full_mask_from_type(segs[2])
                    for o in _ssa_tokens(segs[2]):
                        im = (idx_mask if idx_mask is not None
                              else full_mask(o))
                        if im and add_demand(o, im):
                            changed = True
                elif op == "extractelement" and len(segs) == 2 and vec_w is not None:
                    # With an unknown/dynamic lane index, conservatively
                    # demand the full element width from the vector (in
                    # addition to dres); the index operand itself gets
                    # its full index width.
                    if _operand_value_is_int_const(segs[1]):
                        vec_mask = dres
                    else:
                        vec_mask = dres | ((1 << vec_w) - 1)
                    for o in _ssa_tokens(segs[0]):
                        if vec_mask and add_demand(o, vec_mask):
                            changed = True
                    idx_mask = _operand_full_mask_from_type(segs[1])
                    for o in _ssa_tokens(segs[1]):
                        im = (idx_mask if idx_mask is not None
                              else full_mask(o))
                        if im and add_demand(o, im):
                            changed = True
                else:
                    # Scalable/unknown vector or unrecognised shape:
                    # never drop observed demand.
                    for o in operands:
                        fm = full_mask(o)
                        if fm and add_demand(o, fm):
                            changed = True
            elif op == "shl":
                cval = const_after_comma(rhs)
                sh = cval if cval is not None else None
                for o in operands[:1]:
                    if sh is not None:
                        if add_demand(o, dres >> sh):
                            changed = True
                    elif add_demand(o, dres):
                        changed = True
            elif op == "lshr":
                cval = const_after_comma(rhs)
                for o in operands[:1]:
                    if cval is not None:
                        if add_demand(o, dres << cval):
                            changed = True
                    elif add_demand(o, dres):
                        changed = True
            elif op == "ashr":
                for o in operands:
                    fm = full_mask(o)
                    if fm and add_demand(o, fm):
                        changed = True
            elif op == "select":
                # The condition operand is i1 or <N x i1>: only bit 0
                # of each lane is observable, never the value-width
                # result demand ``dres``.  The true/false arms receive
                # the result demand.
                segs = _split_instr_operands(rhs, "select")
                if len(segs) == 3:
                    for o in _ssa_tokens(segs[0]):
                        if add_demand(o, 1):
                            changed = True
                    for seg in (segs[1], segs[2]):
                        for o in _ssa_tokens(seg):
                            if add_demand(o, dres):
                                changed = True
                else:
                    # Unrecognised shape: conservatively pass both the
                    # condition bit and the full result demand.
                    for o in operands:
                        if add_demand(o, dres | 1):
                            changed = True
            elif op in ("phi", "freeze"):
                for o in operands:
                    if add_demand(o, dres):
                        changed = True
            elif op == "bitcast":
                if _rhs_has_vector_type(rhs):
                    # Vector<->scalar or lane-width-changing bitcasts
                    # remap bit positions; demand full source widths.
                    for o in operands:
                        fm = full_mask(o)
                        if fm and add_demand(o, fm):
                            changed = True
                else:
                    for o in operands:
                        if add_demand(o, dres):
                            changed = True
            elif op in ("icmp", "fcmp"):
                if dres:
                    for o in operands:
                        fm = full_mask(o)
                        if fm and add_demand(o, fm):
                            changed = True
            elif op in ("udiv", "sdiv", "urem", "srem"):
                for o in operands:
                    fm = full_mask(o)
                    if fm and add_demand(o, fm):
                        changed = True
            elif op == "call":
                # arguments already handled as terminals; result demand
                # does not flow into callee arguments beyond that.
                continue
            else:
                for o in operands:
                    fm = full_mask(o)
                    if fm and add_demand(o, fm):
                        changed = True
        if not changed:
            break
    return {ssa: demand.get(ssa, 0) for ssa in tracked_results}

def mask_to_width(mask, full_width):
    if mask == 0:
        return 0
    if mask & (mask + 1) == 0:
        return mask.bit_length()
    return full_width

_COMPILER_SUFFIX_RES = (
    re.compile(r"\.(?:part|isra|constprop|llvm|lto_priv|clone)\.\d+$"),
    re.compile(r"\.cold(?:\.\d+)?$"),
    re.compile(r"\.localalias(?:\.\d+)?$"),
)


def strip_compiler_suffix(name):
    """Strip trailing compiler clone suffixes from a function name
    (``.part.N`` / ``.cold`` / ``.cold.N`` / ``.isra.N`` /
    ``.constprop.N`` / ``.llvm.N`` / ``.lto_priv.N`` /
    ``.localalias`` / ``.localalias.N`` / ``.clone.N``), repeatedly if
    several are stacked."""
    cur = name or ""
    while True:
        nxt = cur
        for pat in _COMPILER_SUFFIX_RES:
            nxt = pat.sub("", nxt)
        if nxt == cur:
            return cur
        cur = nxt


def analyze_demanded(targets, bc_paths, exported_names=None,
                     linked_funcs=None, transitive_ret=False):
    """targets: {gt_name: gt_ret_type}; bc_paths: GT bitcode files to
    scan for call sites; exported_names: never-relax names.
    Returns per-name demanded info.

    Soundness oracle for return-width relaxation:

    * By default (``linked_funcs=None``) every GT body in ``bc_paths``
      counts as a potential caller, including bodies whose functions
      never linked into the target binary (conservative full scan).
      That is the fallback when the ELF ``.symtab`` could not be read.
    * When ``linked_funcs`` is supplied (extracted from the binary's
      ELF ``.symtab`` functions and data objects plus the alignment's
      matched GT names), only define bodies whose name (or
      suffix-normalised base name) is in that set are scanned;
      unlinked archive members are skipped and counted in
      ``filtered_unlinked_defines``, with per-target call sites in
      ``filtered_unlinked_call_sites``.  Module-level lines (global
      initialisers that take a target's address) count when the
      bitcode file contains at least one linked define OR a linked
      global object definition (``@name = ... global/constant ...``).
      A name that matches is always scanned in every TU that defines
      it.
    * When ``transitive_ret`` is true, return-value demand is closed
      over the linked call graph: every scanned function starts with
      a conservative return demand (or zero for ordinary internal
      non-exported, non-address-taken bodies), direct sinks propagate
      immediately, and bits flowing only through a caller's ``ret``
      propagate once that caller's own return becomes demanded.  Roots
      (``main``, exported, address-taken, body-less, or the
      un-filtered fallback scan) keep full width.  If ``linked_funcs``
      is ``None`` the fallback full scan treats all functions as roots
      so the old conservative result is preserved.

    ``demanded_map`` entries include the audit fields
    ``filtered_unlinked_defines``, ``filtered_unlinked_call_sites``,
    ``transitive_ret`` and ``transitive_dead_callers``.
    """
    exported = set(exported_names or ())
    bcs = [p for p in (bc_paths or []) if p and os.path.exists(p)]
    target_set = set(targets)

    linked_set = None
    if linked_funcs is not None:
        vals = [n for n in linked_funcs if n]
        if vals:
            linked_set = set()
            for n in vals:
                linked_set.add(n)
                base = strip_compiler_suffix(n)
                if base:
                    linked_set.add(base)

    def is_linked(name):
        if linked_set is None:
            return True
        return name in linked_set or strip_compiler_suffix(name) in linked_set

    def outside_has_linked_global(lines):
        for line in lines:
            gm = re.match(
                r'^\s*@(?:"((?:\\.|[^"\\])*)"|([A-Za-z0-9_.$-]+))\s*=\s*(.*)$',
                line)
            if not gm:
                continue
            if not re.search(r'\b(?:global|constant)\b', gm.group(3)):
                continue
            if gm.group(1) is not None:
                gname = decode_llvm_string(gm.group(1)).decode(
                    "utf-8", "replace")
            else:
                gname = gm.group(2)
            if gname and is_linked(gname):
                return True
        return False

    filtered_unlinked_defines = 0
    unlinked_defs = []   # skipped [(fn_name, body_lines)]
    scanned_defs = []    # [(fn_name, body_lines)]
    scan_outside = []    # eligible module-level lines
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
        texts = list(ex.map(lambda p: llvm_dis(p), bcs)) if bcs else []
    for text in texts:
        if not text:
            continue
        defines = []
        outside = []
        for fn_name, body in split_functions(text):
            if fn_name is None:
                outside.extend(body)
            else:
                defines.append((fn_name, body))
        if linked_set is None:
            # Cannot determine link membership: conservatively scan
            # module-level address-taken references too.
            scan_outside.extend(outside)
        elif (any(is_linked(n) for n, _ in defines)
              or outside_has_linked_global(outside)):
            # At least one linked define (or linked global object)
            # from this TU: its globals may legitimately reference a
            # target (data-only TUs included).
            scan_outside.extend(outside)
        for fn_name, body in defines:
            if linked_set is not None and not is_linked(fn_name):
                filtered_unlinked_defines += 1
                unlinked_defs.append((fn_name, body))
                continue
            scanned_defs.append((fn_name, body))

    scanned_names = {fn for fn, _ in scanned_defs}
    interesting = target_set | scanned_names
    address_taken = set()

    def scan_address_refs(fn_name, lines):
        for line in lines:
            if re.match(r"\s*declare\b", line):
                continue
            for mref in re.finditer(r"@([A-Za-z0-9_.$-]+)", line):
                ref = mref.group(1)
                if ref not in interesting:
                    continue
                if fn_name is None and re.match(
                        r"\s*(define|declare)\b", line):
                    continue
                if line.startswith("define ") and ref == fn_name:
                    continue
                cm = re.search(r"\b(?:call|invoke)\b[^@]*@(" +
                               re.escape(ref) + r")\s*\(", line)
                if cm and cm.start(1) == mref.start(1):
                    continue
                # Any other mention (global init, arg, store, phi,
                # ptrtoint, ...) is taking the function's address.
                address_taken.add(ref)

    for fn_name, body in scanned_defs:
        scan_address_refs(fn_name, body)
    if scan_outside:
        scan_address_refs(None, scan_outside)

    fn_ret_type = {}
    for fn_name, body in scanned_defs:
        sig = parse_sig_line(body[0]) if body else None
        t = sig["ret"] if sig else None
        old = fn_ret_type.get(fn_name)
        if old is None or (int_bits(t) or 64) > (int_bits(old) or 64):
            fn_ret_type[fn_name] = t

    def full_width_of(fn):
        if fn in targets:
            w = int_bits(targets[fn])
            if w is not None:
                return w
        w = int_bits(fn_ret_type.get(fn))
        return w if w is not None else 64

    def collect_sites(fn_name, body, callee_set):
        sites = []
        for line in body:
            for mref in re.finditer(r"@([A-Za-z0-9_.$-]+)", line):
                ref = mref.group(1)
                if ref not in callee_set:
                    continue
                if line.startswith("define ") and ref == fn_name:
                    continue
                cm = re.search(r"\b(?:call|invoke)\b[^@]*@(" +
                               re.escape(ref) + r")\s*\(", line)
                if not (cm and cm.start(1) == mref.start(1)):
                    continue
                rm = re.match(r'\s*(%("[^"]+"|[^\s=]+))\s*=', line)
                result = rm.group(1) if rm else None
                sites.append({"callee": ref, "result": result})
        return sites

    diagnostics = {
        "filtered_unlinked_defines": filtered_unlinked_defines,
        "transitive_ret": bool(transitive_ret),
    }
    filtered_site_counts = {name: 0 for name in targets}
    for fn_name, body in unlinked_defs:
        for site in collect_sites(fn_name, body, target_set):
            filtered_site_counts[site["callee"]] = (
                filtered_site_counts.get(site["callee"], 0) + 1)

    if not transitive_ret:
        # Historical per-function local demanded-bits oracle (with the
        # optional linked-function body filter above).
        agg = {name: {"call_widths": [], "address_taken":
                      name in address_taken, "n_calls": 0}
               for name in targets}
        for fn_name, body in scanned_defs:
            sites = collect_sites(fn_name, body, target_set)
            if not sites:
                continue
            tracked = {}
            for site in sites:
                ref, result = site["callee"], site["result"]
                agg[ref]["n_calls"] += 1
                if result is None:
                    agg[ref]["call_widths"].append(0)
                else:
                    tracked[result] = int_bits(targets[ref]) or 64
            if tracked:
                masks = demanded_bits_in_function(body, tracked)
                inv = {}
                for site in sites:
                    if site["result"] is not None:
                        inv.setdefault(site["result"], site["callee"])
                for result, mask in masks.items():
                    ref = inv.get(result)
                    if ref:
                        w = mask_to_width(mask, int_bits(targets[ref]) or 64)
                        agg[ref]["call_widths"].append(w)
        out = {}
        for name, gt_ret in targets.items():
            W = int_bits(gt_ret)
            a = agg[name]
            is_exported = name in exported
            if name == "main" or is_exported:
                demanded_width = W
                reason = "exported_or_main"
            elif a["address_taken"]:
                demanded_width = W
                reason = ("no_direct_calls_address_taken"
                          if a["n_calls"] == 0 else "address_taken")
            elif a["n_calls"] == 0:
                demanded_width = 0
                reason = "no_direct_calls"
            else:
                demanded_width = (max(a["call_widths"])
                                  if a["call_widths"] else 0)
                reason = "call_sites"
            if demanded_width is None:
                demanded_ret = gt_ret
            elif demanded_width == 0:
                demanded_ret = "void"
            elif W is not None and demanded_width >= W:
                demanded_ret = gt_ret
            else:
                demanded_ret = f"i{demanded_width}"
            entry = {
                "demanded_ret": demanded_ret,
                "demanded_width": demanded_width,
                "n_direct_calls": a["n_calls"],
                "call_widths": {str(k): v for k, v in sorted(
                    collections.Counter(a["call_widths"]).items())},
                "address_taken": a["address_taken"],
                "exported": is_exported,
                "reason": reason,
                "transitive_dead_callers": 0,
                "filtered_unlinked_call_sites":
                    filtered_site_counts.get(name, 0),
            }
            entry.update(diagnostics)
            out[name] = entry
        return out

    # --- transitive demanded-return fixpoint over the linked call graph ---
    tracked_callees = target_set | scanned_names
    body_infos = []
    site_by_id = {}
    target_site_ids = {name: [] for name in targets}
    bodies_by_fn = collections.defaultdict(list)
    next_sid = 0
    for fn_name, body in scanned_defs:
        sites = collect_sites(fn_name, body, tracked_callees)
        if not sites:
            continue
        info = {"fn": fn_name, "body": body, "sites": []}
        for raw in sites:
            ref, result = raw["callee"], raw["result"]
            width = None
            if result is not None:
                if ref in targets:
                    width = int_bits(targets[ref])
                if width is None:
                    width = int_bits(fn_ret_type.get(ref))
                if width is None:
                    width = 64
            site = {"sid": next_sid, "callee": ref, "result": result,
                    "width": width, "fn": fn_name}
            next_sid += 1
            info["sites"].append(site)
            site_by_id[site["sid"]] = site
            if ref in target_site_ids:
                target_site_ids[ref].append(site["sid"])
        body_infos.append(info)
        bodies_by_fn[fn_name].append(info)

    # Return-demand roots: main / exported / address-taken / no internal
    # body or no trusted call-graph coverage (full unlinked fallback).
    ret_demand = {}
    full_scan_fallback = linked_set is None
    for fn in (scanned_names | target_set):
        w = full_width_of(fn)
        full = (1 << w) - 1 if w and w > 0 else 0
        if (full_scan_fallback or fn == "main" or fn in exported
                or fn in address_taken or fn not in scanned_names):
            ret_demand[fn] = full
        else:
            ret_demand[fn] = 0

    site_masks = {sid: 0 for sid in site_by_id}
    queue = collections.deque()
    in_queue = set()

    def enqueue(fn):
        if fn in scanned_names and fn not in in_queue:
            in_queue.add(fn)
            queue.append(fn)

    def process_body(info, ret_mask):
        tracked = {}
        for site in info["sites"]:
            if site["result"] is not None:
                tracked[site["result"]] = site["width"]
        if not tracked:
            return
        kwargs = {}
        if ret_mask is not None:
            kwargs["ret_demand_mask"] = ret_mask
        masks = demanded_bits_in_function(info["body"], tracked, **kwargs)
        for site in info["sites"]:
            if site["result"] is None:
                continue
            sid = site["sid"]
            mask = masks.get(site["result"], 0)
            old_site = site_masks[sid]
            new_site = old_site | mask
            if new_site != old_site:
                site_masks[sid] = new_site
            if not mask:
                continue
            callee = site["callee"]
            if callee in ret_demand:
                old = ret_demand[callee]
                new = old | mask
                if new != old:
                    ret_demand[callee] = new
                    enqueue(callee)

    # Pass 1: direct observable sinks (ret_demand_mask == 0) propagate
    # immediately, independent of each caller's own return demand.
    for info in body_infos:
        process_body(info, 0)
    for fn in sorted(scanned_names):
        if ret_demand.get(fn, 0):
            enqueue(fn)

    # Pass 2: monotone fixpoint.  Only re-process a caller when its own
    # demanded return mask grew; via-ret demands then flow to callees.
    last_used = {fn: 0 for fn in scanned_names}
    while queue:
        fn = queue.popleft()
        in_queue.discard(fn)
        mask = ret_demand.get(fn, 0)
        if mask == last_used.get(fn, 0):
            continue
        last_used[fn] = mask
        for info in bodies_by_fn.get(fn, []):
            process_body(info, mask)

    out = {}
    for name, gt_ret in targets.items():
        W = int_bits(gt_ret)
        is_exported = name in exported
        sids = target_site_ids.get(name, [])
        n_calls = len(sids)
        widths = []
        dead_calls = 0
        for sid in sids:
            site = site_by_id[sid]
            if site["result"] is None:
                widths.append(0)
                dead_calls += 1
                continue
            mask = site_masks.get(sid, 0)
            w = mask_to_width(mask, site["width"] or 64)
            widths.append(w)
            if w == 0:
                dead_calls += 1
        addr_taken = name in address_taken
        mask_width = W if W is not None else 64
        if name == "main" or is_exported:
            demanded_width = W
            reason = "exported_or_main"
        elif addr_taken:
            demanded_width = W
            reason = ("no_direct_calls_address_taken" if n_calls == 0
                      else "address_taken")
        else:
            mask = ret_demand.get(name, 0)
            demanded_width = mask_to_width(mask, mask_width)
            if n_calls == 0:
                reason = ("no_direct_calls" if name in scanned_names
                          else "no_direct_calls_no_body")
            else:
                reason = "call_sites"
        if demanded_width is None:
            demanded_ret = gt_ret
        elif demanded_width == 0:
            demanded_ret = "void"
        elif W is not None and demanded_width >= W:
            demanded_ret = gt_ret
        else:
            demanded_ret = f"i{demanded_width}"
        entry = {
            "demanded_ret": demanded_ret,
            "demanded_width": demanded_width,
            "n_direct_calls": n_calls,
            "call_widths": {str(k): v for k, v in sorted(
                collections.Counter(widths).items())},
            "address_taken": addr_taken,
            "exported": is_exported,
            "reason": reason,
            "transitive_dead_callers": dead_calls,
            "filtered_unlinked_call_sites":
                filtered_site_counts.get(name, 0),
        }
        entry.update(diagnostics)
        out[name] = entry
    return out

def decide_unified(gt_ret, lifted_ret, demanded_width, never_relax):
    """Return (unified_ret, relaxed_ret_or_None, over_pruned_bool).

    The ``-> void`` relaxation (a lifted ``void`` return unified to
    ``void``) is allowed for *any* non-void GT return -- integer,
    ``ptr`` (``cache_stat_init``: GT ``ptr`` vs lifted ``void``) or
    otherwise -- exactly when no GT caller demands any return bits
    (``demanded_width == 0``) and the name is not never-relax
    (``main`` / exported / feature disabled).  Narrower-integer
    unification below remains integer-only.
    """
    W, L = int_bits(gt_ret), int_bits(lifted_ret)
    if gt_ret == "void":
        return "void", None, False
    if never_relax:
        return gt_ret, None, False
    if lifted_ret == "void":
        if demanded_width == 0:
            return "void", f"{gt_ret}->void", False
        return gt_ret, None, True
    if W is None:
        return gt_ret, None, False
    if L is not None and L < W:
        if demanded_width == 0:
            return "void", f"{gt_ret}->void", False
        if demanded_width is not None and demanded_width <= L:
            return lifted_ret, f"{gt_ret}->{lifted_ret}", False
        return gt_ret, None, True
    return gt_ret, None, False

def apply_gt_wrapper(text, gt_name, unified_ret, gt_sig):
    """Rename @gt_name -> @gt_name_orig everywhere and append a thin
    projection wrapper @gt_name returning ``unified_ret``."""
    orig = gt_name + "_orig"
    patq = re.compile(r'@\"' + re.escape(gt_name) + r'\"')
    pat = re.compile(r"@" + re.escape(gt_name) + r"(?![A-Za-z0-9_.$-])")
    text = patq.sub("@" + orig, text)
    text = pat.sub("@" + orig, text)
    gt_ret = gt_sig["ret"]
    cc = ""
    if gt_sig.get("cc") in CC_KEEP:
        cc = gt_sig["cc"] + " "
    params = ", ".join(f"{t} %gt_arg{i}" for i, t in enumerate(gt_sig["param_types"]))
    args = ", ".join(f"{t} %gt_arg{i}" for i, t in enumerate(gt_sig["param_types"]))
    lines = [f"define {cc}{unified_ret} {quote_name(gt_name)}({params}) {{", "entry:"]
    if unified_ret == "void":
        if gt_ret == "void":
            lines.append(f"  call {cc}void @{orig}({args})")
        else:
            lines.append(f"  call {cc}{gt_ret} @{orig}({args})")
        lines.append("  ret void")
    elif unified_ret == gt_ret:
        lines.append(f"  %canon.wrap.ret = call {cc}{gt_ret} @{orig}({args})")
        lines.append(f"  ret {gt_ret} %canon.wrap.ret")
    else:
        lines.append(f"  %canon.wrap.ret = call {cc}{gt_ret} @{orig}({args})")
        lines.append(f"  %canon.wrap.trunc = trunc {gt_ret} %canon.wrap.ret to {unified_ret}")
        lines.append(f"  ret {unified_ret} %canon.wrap.trunc")
    lines.append("}")
    return text.rstrip() + "\n\n" + "\n".join(lines) + "\n"

def inline_named_callee(text, callee_name):
    """Mark ``define @<callee_name>`` alwaysinline and inline it."""
    pat = re.compile(r"^define [^\n]*@" + re.escape(callee_name) +
                     r"\([^\n]*\)[^\n]*\{\s*$", re.M)

    def repl(m):
        line = m.group(0)
        if "alwaysinline" in line:
            return line
        return line[:-1].rstrip() + " alwaysinline {"

    marked, n = pat.subn(repl, text, count=1)
    if n != 1:
        return False, text, f"mark_matches={n}"
    ok, out, err = opt_pass(marked, "always-inline", "gtinl")
    if not ok:
        return False, text, f"opt_always_inline_failed: {err}"
    return True, out, ""

def build_gt_v2(gt_text, gt_name, gt_sig, unified_ret, use_mem2reg):
    """strip -> (optional GT projection wrapper) -> mem2reg -> strip ->
    inline the renamed original into the wrapper -> strip.

    Inlining the original is essential: Alive2 treats a call to a
    sibling definition in the same module as an unknown external
    ("function did not return" / return-domain mismatch), so the GT
    target function must be self-contained, mirroring the lifted side.
    """
    text, st1 = strip_text(gt_text)
    wrapped = unified_ret != gt_sig["ret"]
    if wrapped:
        text = apply_gt_wrapper(text, gt_name, unified_ret, gt_sig)
    mem_ok, mem_err = False, ""
    if use_mem2reg:
        mem_ok, mem_text, mem_err = opt_pass(text, "mem2reg", "gt")
        if mem_ok:
            text, _st2 = strip_text(mem_text)
    inline_ok, inline_msg = True, ""
    if wrapped:
        inline_ok, inlined, inline_msg = inline_named_callee(
            text, gt_name + "_orig")
        if inline_ok:
            text, _st3 = strip_text(inlined)
    return text, {"strip1": st1, "mem2reg_ok": mem_ok, "mem2reg_err": mem_err,
                  "gt_inline_ok": inline_ok, "gt_inline_msg": inline_msg}

def inline_lifted_text(canon_text, gt_name):
    """Mark @<gt>_lifted alwaysinline and inline it into the wrapper."""
    pat = re.compile(r"^define [^\n]*@" + re.escape(gt_name) +
                     r"_lifted\(.*\)[^\n]*\{\s*$", re.M)

    def repl(m):
        line = m.group(0)
        if "alwaysinline" in line:
            return line
        return line[:-1].rstrip() + " alwaysinline {"

    marked, n = pat.subn(repl, canon_text, count=1)
    if n != 1:
        return False, canon_text, f"wrapper_mark_matches={n}"
    ok, out, err = opt_pass(marked, "always-inline", "lift")
    if not ok:
        return False, marked, f"opt_always_inline_failed: {err}"
    return True, out, ""

def apply_lifted_ret_transform(text, gt_name, unified_ret, gt_ret):
    """Change every ``ret gt_ret`` of the target function to unified_ret
    (inserting a trunc for the narrower case, dropping the value for
    void).  Lines after the target function are left untouched."""
    lines = text.splitlines()
    out = []
    in_target = False
    counter = 0
    for line in lines:
        if not in_target and line.startswith("define "):
            h = parse_header(line)
            if h and h["name"] == gt_name:
                in_target = True
                out.append(format_header(h, ret_override=unified_ret))
                continue
        if in_target and line.strip() == "}":
            in_target = False
            out.append(line)
            continue
        if in_target:
            m = re.match(r"^(\s*)ret\s+(\S+)\s+(.+?)\s*$", line)
            if m and m.group(2) == gt_ret:
                indent, val = m.group(1), m.group(3)
                if unified_ret == "void":
                    out.append(f"{indent}ret void")
                else:
                    counter += 1
                    fresh = f"%canon.relax{counter}"
                    out.append(f"{indent}{fresh} = trunc {gt_ret} {val} to {unified_ret}")
                    out.append(f"{indent}ret {unified_ret} {fresh}")
                continue
        out.append(line)
    return "\n".join(out) + "\n"

def _parse_int_operand(tok):
    tok = tok.strip()
    if tok.startswith("%"):
        return ("ssa", tok)
    try:
        return ("const", int(tok, 0))
    except ValueError:
        return ("other", tok)

def symbolize_rodata(text, ctx):
    lines = text.splitlines()
    existing_ssas = set()
    for line in lines:
        existing_ssas.update(re.findall(SSA_RE, line))
    counter = [0]

    def fresh(prefix):
        while True:
            counter[0] += 1
            name = f"%canon.rodata.{prefix}{counter[0]}"
            bare = name[1:]
            if bare not in existing_ssas:
                existing_ssas.add(bare)
                return name

    ptr_int = {}    # int ssa -> (base_token, offset_tree)
    ptr_gep = {}    # ptr ssa -> (base_token, offset_tree)
    gep_defs = {}   # gep-introduced ptr ssa -> (base_token, offset_tree)
    shl_defs = {}   # shl result ssa -> (operand ssa, type, shift amount)
    bases_used = []
    stats = collections.Counter()

    def safe_resolve(addr, indexed=False):
        # CanonContext.resolve_address has a latent KeyError in
        # _gt_const_at when several GT constants match interior offsets
        # (observed on O2/dirname); treat failures as "unresolved".
        # ``indexed`` marks a bare table base in ``add %idx, BASE``
        # (jump-table loads): synthetic .rodata globals for such bases
        # must span the whole table, not stop at the first NUL byte.
        try:
            return ctx.resolve_address(addr, indexed=indexed)
        except TypeError:
            try:
                return ctx.resolve_address(addr)
            except Exception:
                return None
        except Exception:
            return None

    def reg_res(res):
        try:
            ctx.register_for_resolved(res)
        except Exception:
            pass
        b = "@" + res["name"]
        if b not in bases_used:
            bases_used.append(b)
        stats["rodata_bases"] += 1

    def ssa_tree(ssa, width):
        return ("ssa", ssa, width or "i64")

    def materialize(tree, emit):
        """Emit offset computation, return (index_expr, 'i64')."""
        kind = tree[0]
        if kind == "zero":
            return "0"
        if kind == "const":
            return str(tree[1])
        if kind == "ssa":
            _k, ssa, width = tree
            if width == "i64":
                return ssa
            fr = fresh("off")
            emit.append(f"  {fr} = zext {width} {ssa} to i64")
            return fr
        if kind in ("add", "sub"):
            a = materialize(tree[1], emit)
            b = materialize(tree[2], emit)
            if a == "0" and kind == "add":
                return b
            if b == "0" and kind == "add":
                return a
            if b == "0" and kind == "sub":
                return a
            try:
                return str(int(a) + int(b)) if kind == "add" else str(int(a) - int(b))
            except ValueError:
                pass
            fr = fresh("off")
            emit.append(f"  {fr} = {kind} i64 {a}, {b}")
            return fr
        return "0"

    def _synthetic_payload(base_token):
        """Section bytes behind a synthetic ``@__rodata_<addr>`` base."""
        if not base_token.startswith("@__rodata_"):
            return None
        name = base_token[1:].strip('"')
        ro = ctx.cd.section_data.get(".rodata") if ctx is not None else None
        if not ro:
            return None
        sec_base, data = ro
        for sbase, (nm, slen) in (getattr(ctx, "synthetics", {}) or {}).items():
            if nm == name:
                off = sbase - sec_base
                if 0 <= off and off + slen <= len(data):
                    return data[off : off + slen]
                return None
        try:
            addr = int(name[len("__rodata_") :], 16)
        except ValueError:
            return None
        off = addr - sec_base
        if not (0 <= off < len(data)):
            return None
        try:
            length = ctx._synthetic_rodata_bound(addr, sec_base, data)
        except Exception:
            return None
        return data[off : off + length]

    def _fold_index_tree(tree):
        """Derive (elem_ssa, elem_type, scale, const_off) from an
        offset tree whose value is ``elem * scale + const_off`` where
        ``elem`` is a ``shl`` operand (or the SSA itself, scale 1)."""
        off = 0
        cur = tree
        while True:
            if cur[0] == "ssa":
                _k, ssa, width = cur
                if ssa in shl_defs:
                    elem, etype, shift = shl_defs[ssa]
                    return (elem, etype, 1 << shift, off)
                return (ssa, width or "i64", 1, off)
            if cur[0] == "add":
                a, b = cur[1], cur[2]
                if b[0] == "const":
                    off += b[1]
                    cur = a
                    continue
                if a[0] == "const":
                    off += a[1]
                    cur = b
                    continue
                return None
            return None

    def _try_fold_indexed_load(line):
        """Fold ``load <iN>, ptr %p`` from a large synthetic table into
        a select chain over the table entries, or return None.

        Alive2 approximates away constant initializers larger than
        ~128-256 bytes, so an indexed jump-table load from a
        correctly-sized synthetic global still fails to prove.  The
        table bytes are known verbatim from the binary section, so
        the loaded value is a pure function of the element index:
        replace the load with per-entry ``icmp eq``/``select`` steps
        (the final select is the load result; an out-of-range index
        yields poison, which is unreachable on guarded paths (strictly
        sounder than entry 0 -- Alive2 cannot refine poison to a
        concrete GT value, so an unguarded index fails rather than
        fabricating a proof).  Only plain integer loads with
        alignment <= 1 from synthetic bases larger than 128 bytes
        are folded.
        """
        m = re.match(
            r'^(\s*)(' + SSA_RE + r')\s*=\s*load\s+(i\d+)\s*,\s*ptr\s+'
            r'(' + SSA_RE + r')\s*(?:,\s*align\s+(\d+))?\s*$', line)
        if not m:
            return None
        # SSA_RE carries an inner capture, hence groups 2/3 and 5/6.
        indent, result, ptype, ptr_tok, align_s = (
            m.group(1), m.group(2), m.group(4), m.group(5), m.group(7))
        bits = int(ptype[1:])
        if bits not in (8, 16, 32, 64):
            return None
        if align_s and int(align_s) > 1:
            return None
        info = gep_defs.get(ptr_tok) or ptr_gep.get(ptr_tok)
        if info is None:
            return None
        base_token, tree = info
        payload = _synthetic_payload(base_token)
        if payload is None or len(payload) <= 128:
            return None
        esz = bits // 8
        folded = _fold_index_tree(tree)
        if folded is None:
            return None
        elem, etype, scale, const_off = folded
        if const_off < 0 or const_off >= len(payload):
            return None
        if scale not in (1, esz):
            return None
        count = (len(payload) - const_off) // esz
        if count < 2 or count > 512:
            return None
        vals = [int.from_bytes(payload[const_off + j * esz : const_off + (j + 1) * esz],
                                "little")
                for j in range(count)]
        emit = []
        prev = f"{ptype} poison"
        for k in reversed(range(count)):
            cond_val = k if scale == esz else k * esz
            cmp_ssa = fresh("foldcmp")
            emit.append(f"{indent}{cmp_ssa} = icmp eq {etype} {elem}, {cond_val}")
            target = result if k == 0 else fresh("fold")
            emit.append(f"{indent}{target} = select i1 {cmp_ssa}, {ptype} {vals[k]}, {prev}")
            prev = f"{ptype} {target}"
        stats["rodata_load_folded"] += 1
        return emit

    out_lines = []
    in_func = False
    for line in lines:
        if line.startswith("define "):
            in_func = True
            out_lines.append(line)
            continue
        if in_func and line.strip() == "}":
            in_func = False
            ptr_int.clear()
            ptr_gep.clear()
            gep_defs.clear()
            shl_defs.clear()
            out_lines.append(line)
            continue
        if not in_func:
            out_lines.append(line)
            continue

        # --- inttoptr sink ---
        m_ip = re.match(
            r'^(\s*)(%("[^"]+"|[^\s=]+))\s*=\s*inttoptr\s+(i\d+)\s+(.+?)\s+to\s+ptr\s*$',
            line)
        if m_ip:
            indent, result, _ty, operand = m_ip.group(1), m_ip.group(2), m_ip.group(4), m_ip.group(5).strip()
            info = None
            if operand.startswith("%") and operand in ptr_int:
                info = ptr_int[operand]
            elif re.fullmatch(r"-?\d+", operand):
                res = safe_resolve(int(operand))
                if res and res.get("kind") in ("gt_const", "global", "func", "synthetic_rodata"):
                    reg_res(res)
                    info = ("@" + res["name"], ("const", res["offset"]))
                    stats["inttoptr_const_symbolized"] += 1
            else:
                # const-expr forms: ptrtoint (ptr @g to i64) / gep const-expr
                pm = re.fullmatch(r"ptrtoint\s*\(\s*ptr\s+(.+?)\s+to\s+i\d+\s*\)", operand)
                gm = re.fullmatch(
                    r"getelementptr\s*(?:inbounds\s*)?\(\s*i8\s*,\s*ptr\s+(.+?)\s*,\s*(i\d+)\s+(.+?)\s*\)",
                    operand)
                if pm and pm.group(1).startswith("@"):
                    info = (pm.group(1), ("zero",))
                elif gm:
                    base, ity, idx = gm.group(1), gm.group(2), gm.group(3)
                    tree = ("const", int(idx)) if re.fullmatch(r"-?\d+", idx) else ssa_tree(idx, ity)
                    info = (base, tree)
            if info is not None:
                base, tree = info
                emit = []
                idx_expr = materialize(tree, emit)
                out_lines.extend(emit)
                out_lines.append(
                    f"{indent}{result} = getelementptr i8, ptr {base}, i64 {idx_expr}")
                gep_defs[result] = (base, tree)
                stats["inttoptr_symbolized"] += 1
                continue
            out_lines.append(line)
            continue

        # --- generic inline inttoptr const-expr in other lines ---
        def _ip_repl(m):
            addr = int(m.group(1))
            res = safe_resolve(addr)
            if res is None or res.get("kind") not in ("gt_const", "global", "func", "synthetic_rodata"):
                return m.group(0)
            reg_res(res)
            stats["inttoptr_inline_symbolized"] += 1
            return ctx.ptr_expr(res)

        line2 = re.sub(r"inttoptr\s*\(\s*i\d+\s+(\d+)\s+to\s+ptr\s*\)", _ip_repl, line)
        if line2 != line:
            line = line2

        # --- indexed synthetic-table load folding ---
        folded_load = _try_fold_indexed_load(line)
        if folded_load is not None:
            out_lines.extend(folded_load)
            continue

        # --- definitions: track provenance ---
        dm = re.match(r'^\s*(%("[^"]+"|[^\s=]+))\s*=\s*(.+)$', line)
        if dm:
            result = dm.group(1)
            rhs = dm.group(3).strip()
            # GEP defining a pointer
            gm = re.match(
                r"getelementptr\s*(?:inbounds\s+)?(?:nuw\s+|nusw\s+)?(i\d+)\s*,\s*ptr\s+(.+?)\s*,\s*(i\d+)\s+(.+?)\s*$",
                rhs)
            if gm and gm.group(1) == "i8":
                base = gm.group(2).strip()
                ity, idx = gm.group(3), gm.group(4).strip()
                tree = ("const", int(idx)) if re.fullmatch(r"-?\d+", idx) else \
                    (ssa_tree(idx, ity) if idx.startswith("%") else None)
                if tree is not None and (base.startswith("@") or base.startswith("%")):
                    ptr_gep[result] = (base, tree)
            # ptrtoint
            pm = re.match(r"ptrtoint\s+ptr\s+(.+?)\s+to\s+(i\d+)\s*$", rhs)
            if pm:
                po = pm.group(1).strip()
                info = None
                if po.startswith("@"):
                    gname = po[1:].strip('"')
                    if gname in ctx.gt_globals:
                        ctx.register_global(gname, ctx.gt_globals[gname]["line"])
                    elif gname in ctx.cd.lifted_globals:
                        ctx.register_global(gname, ctx.cd.lifted_globals[gname])
                    info = (po, ("zero",))
                elif po in ptr_gep:
                    info = ptr_gep[po]
                elif po.startswith("%"):
                    info = (po, ("zero",))
                else:
                    gem = re.fullmatch(
                        r"getelementptr\s*(?:inbounds\s*)?\(\s*i8\s*,\s*ptr\s+(.+?)\s*,\s*(i\d+)\s+(.+?)\s*\)",
                        po)
                    if gem:
                        ity, idx = gem.group(2), gem.group(3)
                        tree = ("const", int(idx)) if re.fullmatch(r"-?\d+", idx) else ssa_tree(idx, ity)
                        info = (gem.group(1), tree)
                if info:
                    ptr_int[result] = info
            # casts propagate provenance
            cm = re.match(r"(zext|sext|trunc)\s+(?:nneg\s+)?(i\d+)\s+(%[^\s,]+)\s+to\s+(i\d+)", rhs)
            if cm and cm.group(3) in ptr_int:
                ptr_int[result] = ptr_int[cm.group(3)]
            # shl by a constant (table index scaling for load folding)
            shm = re.match(
                r"shl\s+(?:nuw\s+|nsw\s+|exact\s+)*?(i\d+)\s+(%[^\s,]+),\s*(\d+)\s*$",
                rhs)
            if shm:
                shl_defs[result] = (shm.group(2), shm.group(1), int(shm.group(3)))
            # binary ops
            bm = re.match(
                r"(add|sub|or|xor)\s+(?:nuw\s+|nsw\s+|exact\s+|disjoint\s+)*?(i\d+)\s+(.+?),\s*(.+?)\s*$",
                rhs)
            if bm:
                op, ty = bm.group(1), bm.group(2)
                o1 = _parse_int_operand(bm.group(3))
                o2 = _parse_int_operand(bm.group(4))
                info = None
                # rules with a provenanced SSA operand
                for mine, other, mine_first in ((o1, o2, True), (o2, o1, False)):
                    if mine[0] == "ssa" and mine[1] in ptr_int:
                        base, tree = ptr_int[mine[1]]
                        if other[0] == "const":
                            c = other[1]
                            if op == "add":
                                info = (base, ("add", tree, ("const", c)))
                            elif op == "sub" and mine_first:
                                info = (base, ("sub", tree, ("const", c)))
                            elif op in ("or", "xor") and c == 0:
                                info = (base, tree)
                        elif other[0] == "ssa":
                            ot = ssa_tree(other[1], ty)
                            if op == "add":
                                info = (base, ("add", tree, ot))
                            elif op == "sub" and mine_first:
                                info = (base, ("sub", tree, ot))
                            elif op in ("or", "xor"):
                                info = (base, ("add", tree, ot))
                        break
                # bare address constant + index SSA
                if info is None:
                    for cop, iop, cop_first in ((o1, o2, True), (o2, o1, False)):
                        if cop[0] == "const" and cop[1] > 0 and iop[0] == "ssa" \
                                and iop[1] not in ptr_int and op in ("add", "or", "xor"):
                            res = safe_resolve(cop[1], indexed=True)
                            if res and res.get("kind") in ("gt_const", "global", "func", "synthetic_rodata"):
                                reg_res(res)
                                tree = ssa_tree(iop[1], ty)
                                if res["offset"]:
                                    tree = ("add", tree, ("const", res["offset"]))
                                info = ("@" + res["name"], tree)
                                stats["base_const_symbolized"] += 1
                                break
                if info is not None:
                    ptr_int[result] = info
        out_lines.append(line)

    text2 = "\n".join(out_lines) + "\n"
    if stats.get("rodata_load_folded"):
        # Folded loads no longer reference their synthetic table;
        # drop now-unreferenced synthetic definitions (a large
        # constant initializer would otherwise still be approximated
        # away by Alive2 even when unused, and is dead weight).
        _lines = text2.splitlines()
        # Drop GEP definitions of synthetic bases whose only use was
        # the folded load (now-dead address arithmetic).
        _tok_counts = collections.Counter(
            m.group(0) for m in re.finditer(r'%("[^"]+"|[A-Za-z0-9_.$-]+)', text2))
        _kept_gep = []
        for _l in _lines:
            _dm = re.match(r'^\s*(%("[^"]+"|[^\s=]+))\s*=\s*getelementptr\b.*@__(?:rodata|data)_[0-9a-fA-F]+', _l)
            if _dm and _tok_counts.get(_dm.group(1), 0) <= 1:
                continue
            _kept_gep.append(_l)
        _lines = _kept_gep
        text2 = "\n".join(_lines) + "\n"
        _kept = []
        for _li, _l in enumerate(_lines):
            _m = re.match(r'^@(__rodata_[0-9a-fA-F]+|__data_[0-9a-fA-F]+)\s*=', _l)
            if _m:
                _pat = re.compile(r"@" + re.escape(_m.group(1)) + r"(?![A-Za-z0-9_.$-])")
                if not any(_pat.search(_o) for _j, _o in enumerate(_lines) if _j != _li):
                    continue
            _kept.append(_l)
        text2 = "\n".join(_kept) + "\n"
    # insert needed globals/declares before first define
    defined = set(re.findall(r"^@([A-Za-z0-9_.$-]+)\s*=", text2, re.M))
    declared = set()
    for line in text2.splitlines():
        if line.startswith("declare "):
            h = parse_header(line)
            if h:
                declared.add(h["name"])
    inserts = []
    for name, def_line in ctx.needed_globals.items():
        if name not in defined and (name.startswith("__rodata_") or name.startswith("__data_")) \
                and not re.search(r"@" + re.escape(name) + r"(?![A-Za-z0-9_.$-])", text2):
            continue
        if name not in defined:
            clean, _st = strip_text(def_line + "\n")
            inserts.extend(l for l in clean.splitlines() if l.strip())
            stats["globals_inserted"] += 1
    for name, decl_line in ctx.needed_decls.items():
        if name not in declared and name not in defined:
            clean, _st = strip_text(decl_line + "\n")
            inserts.extend(l for l in clean.splitlines() if l.strip())
            stats["decls_inserted"] += 1
    if inserts:
        text2_lines = text2.splitlines()
        for i, l in enumerate(text2_lines):
            if l.startswith("define "):
                text2_lines[i:i] = inserts + [""]
                break
        text2 = "\n".join(text2_lines) + "\n"
    return text2, {"stats": dict(stats), "bases": sorted(set(bases_used))}

def build_lifted_v2(canon_text, gt_name, gt_ret, unified_ret, use_rodata, ctx):
    inline_ok, inlined, inline_msg = inline_lifted_text(canon_text, gt_name)
    text = inlined
    if unified_ret != gt_ret:
        text = apply_lifted_ret_transform(text, gt_name, unified_ret, gt_ret)
    text, strip_stats = strip_text(text)
    rodata_info = {"stats": {}, "bases": []}
    if use_rodata and ctx is not None:
        text, rodata_info = symbolize_rodata(text, ctx)
    return text, {"inline_ok": inline_ok, "inline_msg": inline_msg,
                  "strip": strip_stats, "rodata": rodata_info}

def target_sig_of(text, gt_name):
    for line in text.splitlines():
        if line.startswith("define "):
            h = parse_header(line)
            if h and h["name"] == gt_name:
                return h["ret"], [t for t, _n in h["params"]]
    return None, None


# Shim for the ``cv2.<name>`` references in the v2b/v2c sections.
cv2 = types.SimpleNamespace(
    ATTR_WORDS=ATTR_WORDS, LLVM_DIS=LLVM_DIS, META_ATTACH_RE=META_ATTACH_RE,
    OPT=OPT, format_header=format_header, opt_pass=opt_pass,
    parse_header=parse_header, strip_text=strip_text, verify_text=verify_text,
)



# --- v2b stage: dead params / call-void / pointer lift ----------

NAME_CHARS = r"A-Za-z0-9_.$-"

def is_int_type(t):
    return int_bits(t) is not None

def wrap_int_text(val, gbits):
    """Represent val as an LLVM constant of width gbits (signed display)."""
    u = val & ((1 << gbits) - 1)
    if u >= (1 << (gbits - 1)):
        u -= 1 << gbits
    return str(u)

def parse_int_literal(s):
    s = (s or "").strip()
    try:
        return int(s, 10)
    except ValueError:
        pass
    try:
        return int(s, 0)
    except ValueError:
        return None

def strip_comment(line):
    """Cut a trailing LLVM comment (';' outside a string literal)."""
    in_str = False
    i = 0
    while i < len(line):
        ch = line[i]
        if in_str:
            if ch == "\\":
                i += 2
                continue
            if ch == '"':
                in_str = False
        elif ch == '"':
            in_str = True
        elif ch == ";":
            return line[:i]
        i += 1
    return line

def strip_comment_and_mask_strings(line):
    """Strip ``;`` comments and blank quoted string literal contents.

    Quoted identifiers (``%"name"``/``@"name"``) and quoted block label
    definitions (``"name":``) are preserved verbatim; all other
    double-quoted string literals (``c"..."``, metadata strings, inline
    asm templates) become ``""`` so text inside them can never be
    mistaken for IR labels or operands.
    """
    out = []
    i = 0
    n = len(line)
    while i < n:
        ch = line[i]
        if ch == ";":
            break
        if ch != '"':
            out.append(ch)
            i += 1
            continue
        start = i
        i += 1
        while i < n:
            if line[i] == "\\" and i + 1 < n:
                i += 2
                continue
            if line[i] == '"':
                i += 1
                break
            i += 1
        end = i
        prev = line[start - 1] if start > 0 else ""
        nxt = end
        while nxt < n and line[nxt] in " \t":
            nxt += 1
        if prev in "%@" or (nxt < n and line[nxt] == ":"):
            out.append(line[start:end])
        else:
            out.append('""')
    return "".join(out)

VALUE_KEYWORDS = {
    "null", "true", "false", "zeroinitializer", "undef", "poison",
    "ptrtoint", "inttoptr", "getelementptr", "bitcast", "addrspacecast",
}

CONST_EXPR_STARTERS = ("ptrtoint", "inttoptr", "getelementptr", "bitcast",
                       "addrspacecast", "trunc", "zext", "sext")

def parse_typed_operand(tok):
    """Split a typed operand like ``i64 %x`` / ``ptr @g`` / ``i32 0``.

    Returns (type_str, value_str) or (None, None).  Attribute words
    between type and value (noundef etc.) are dropped, which is fine
    because v2b always rebuilds call arguments from scratch.
    """
    toks = cp.split_ws_top((tok or "").strip())
    if len(toks) < 2:
        return None, None
    type_toks = []
    i = 0
    while i < len(toks):
        t = toks[i]
        if i > 0:
            base = t.split("(", 1)[0]
            if t.startswith("%") or t.startswith("@") or t in VALUE_KEYWORDS \
                    or t.startswith(CONST_EXPR_STARTERS) \
                    or re.fullmatch(r"-?(0[xX][0-9a-fA-F]+|\d+)", t) \
                    or t in ("{", "[", "<"):
                break
            if t in cv2.ATTR_WORDS or base in cv2.ATTR_WORDS \
                    or base in ("captures", "dereferenceable", "range",
                                "memory", "align"):
                i += 1
                continue
        type_toks.append(t)
        i += 1
    if i >= len(toks) or not type_toks:
        return None, None
    return " ".join(type_toks), " ".join(toks[i:])

def is_zero_value(val):
    if val is None:
        return False
    v = val.strip()
    if v in ("0", "null", "zeroinitializer"):
        return True
    n = parse_int_literal(v)
    return n == 0

def header_map(text):
    """{name: header} for declare lines, plus set of defined names."""
    declares = {}
    defines = set()
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("declare ") or s.startswith("define "):
            h = cv2.parse_header(line)
            if h is None:
                continue
            if h["kind"] == "declare":
                declares[h["name"]] = h
            else:
                defines.add(h["name"])
    return declares, defines

CALL_LINE_RE = re.compile(
    r'^(\s*)(?:(%(?:"[^"]+"|[A-Za-z0-9_.$-]+))\s*=\s*)?'
    r'((?:tail\s+|musttail\s+|notail\s+)?)(call|invoke)\s+(.*)$')

CALLEE_RE = re.compile(r'@("(?:[^"]+)"|[A-Za-z0-9_.$-]+)\s*\(')

def parse_call_site(line):
    """Parse a call/invoke line into head/args/suffix pieces, or None."""
    m = CALL_LINE_RE.match(line.rstrip("\n"))
    if not m:
        return None
    indent, result, tail, kw, rest = m.groups()
    cm = CALLEE_RE.search(rest)
    if not cm:
        return None
    name = cm.group(1).strip('"')
    open_idx = rest.index("(", cm.start())
    close_idx = cp.find_matching(rest, open_idx)
    if close_idx < 0:
        return None
    args_str = rest[open_idx + 1:close_idx]
    args = [a.strip() for a in cp.split_top_level(args_str)] if args_str.strip() else []
    return {
        "indent": indent, "result": result, "tail": tail or "", "kw": kw,
        "prefix": rest[:cm.start()], "callee_token": rest[cm.start():open_idx].strip(),
        "name": name, "args": args, "suffix": rest[close_idx + 1:],
        "raw": line.rstrip("\n"),
    }

def rebuild_call(site, args, prefix=None, result_marker=None):
    """Rebuild a call line preserving everything except the arg list.

    ``result_marker``: None keeps the original result assignment;
    a string replaces it; "" drops it.
    """
    if result_marker is None:
        res = f"{site['result']} = " if site["result"] else ""
    elif result_marker == "":
        res = ""
    else:
        res = f"{result_marker} = "
    pre = prefix if prefix is not None else site["prefix"]
    return (f"{site['indent']}{res}{site['tail']}{site['kw']} {pre}"
            f"{site['callee_token']}({', '.join(args)}){site['suffix']}")

def find_declare_line(lines, name):
    for i, line in enumerate(lines):
        s = line.strip()
        if s.startswith("declare "):
            h = cv2.parse_header(line)
            if h and h["name"] == name:
                return i
    return -1

def find_call_sites(lines):
    """[(line_idx, site)] for every parseable direct call/invoke line."""
    out = []
    for i, line in enumerate(lines):
        core = strip_comment(line) if line.lstrip().startswith("%") else line
        site = parse_call_site(core)
        if site:
            out.append((i, site))
    return out

def _clean_bc_text(text):
    out = []
    for line in text.splitlines():
        if line.startswith("!"):
            continue
        if "#dbg" in line or "@llvm.dbg." in line:
            continue
        line = cv2.META_ATTACH_RE.sub("", line)
        out.append(line.rstrip())
    return "\n".join(out) + "\n"

_BC_NORM_CACHE = align_mod.BoundedCache(maxsize=512)


class _BCAnalysisBundle:
    """Shared parsed result for one GT bitcode file.

    ``body_text`` is the once-normalized ``strip_text`` +
    ``opt -passes=mem2reg,dce -S`` IR (or the stripped text when opt
    failed), with ``dead_funcs`` and ``width_funcs`` parsed from it
    exactly like the historical per-pass scans.
    """

    __slots__ = ("body_text", "opt_ok", "dead_funcs", "width_funcs")

    def __init__(self, body_text, opt_ok, dead_funcs, width_funcs):
        self.body_text = body_text
        self.opt_ok = opt_ok
        self.dead_funcs = dead_funcs
        self.width_funcs = width_funcs


def _bc_norm_cache_key(path):
    if not path:
        return None
    try:
        st = os.stat(path)
    except OSError:
        return None
    return (os.path.abspath(path), st.st_size, st.st_mtime_ns,
            LLVM_DIS, OPT)


def _parse_bc_dead_uses(h, body):
    """Parse parameter uses for one define (the old ``_analyze_bc`` body)."""
    param_names = [pname for (_t, pname) in h["params"]]
    named = {p for p in param_names if p}
    uses = {p: [] for p in named}
    name_re = None
    if named:
        alts = "|".join(re.escape(p) for p in sorted(
            named, key=len, reverse=True))
        name_re = re.compile(r"(?:" + alts + r")(?![" + NAME_CHARS + r"])")
    for bline in body:
        core = strip_comment(bline)
        if "@llvm.dbg." in core or "@llvm.lifetime" in core:
            # lifetime intrinsics only mention allocas; dbg uses
            # metadata operands that are not real parameter uses.
            if "@llvm.dbg." in core:
                continue
        site = parse_call_site(core)
        if site is not None and name_re is not None:
            # occurrences inside arg i -> ("call", callee, i);
            # occurrences elsewhere (callee/result) -> other.
            hit_args = set()
            for ai, atext in enumerate(site["args"]):
                for mm in name_re.finditer(atext):
                    uses[mm.group(0)].append(("call", site["name"], ai))
                    hit_args.add(mm.group(0))
            # any param token in the non-arg part of the line
            head = core[:core.index("(")] if "(" in core else core
            for mm in name_re.finditer(head):
                uses[mm.group(0)].append(("other", None, None))
        elif name_re is not None:
            for mm in name_re.finditer(core):
                uses[mm.group(0)].append(("other", None, None))
    return param_names, uses


def _parse_bc_analysis_bundle(body_text, opt_ok):
    dead_funcs = {}
    width_funcs = []
    lines = body_text.splitlines()
    i = 0
    while i < len(lines):
        line = lines[i]
        if line.lstrip().startswith("define "):
            h = cv2.parse_header(line)
            body = [line]
            i += 1
            while i < len(lines) and lines[i].strip() != "}":
                body.append(lines[i])
                i += 1
            if h is not None:
                param_names, uses = _parse_bc_dead_uses(h, body[1:])
                dead_funcs[h["name"]] = (param_names, uses)
                width_funcs.append((
                    h["name"],
                    tuple((t, n) for (t, n) in h["params"]),
                    tuple(body),
                    bool(h["vararg"]),
                ))
            i += 1
            continue
        i += 1
    return _BCAnalysisBundle(body_text, opt_ok, dead_funcs,
                             tuple(width_funcs))


def _compute_bc_analysis(path):
    raw_full = align_mod.bc_disassembly(path, LLVM_DIS, timeout=60)
    if raw_full is None:
        return None
    try:
        # strip_text (not just debug lines) matters: O0 clang output
        # carries `optnone` in the attribute group, which makes
        # mem2reg/dce skip the function entirely.  Rebuilding headers
        # without optnone (v2's proven strip) lets the passes run.
        # LLVM 22 `#dbg_declare` records must be dropped first: they
        # reference metadata nodes that strip_text deletes, which
        # would make opt fail on the whole module.
        raw = "\n".join(l for l in raw_full.splitlines()
                        if not l.lstrip().startswith("#dbg"))
        text, _strip_stats = cv2.strip_text(raw)
    except Exception:
        return None
    ok, opt_text, _err = cv2.opt_pass(text, "mem2reg,dce", suffix="dead")
    body_text = opt_text if ok else text
    return _parse_bc_analysis_bundle(body_text, ok)


def _get_bc_analysis(path):
    key = _bc_norm_cache_key(path)
    if key is None:
        return None
    return _BC_NORM_CACHE.get_or_compute(
        key, lambda: _compute_bc_analysis(path),
        cacheable=lambda value: value is not None and value.opt_ok)


def _prewarm_bc_analysis(bc_paths, workers=8):
    """Populate the normalized per-BC cache in the parent process.

    Downstream ProcessPool workers are forked after this prewarm and
    inherit the cache copy-on-write, so each bitcode is really
    disassembled/optimized/parsed once per case even in the parallel
    width fixpoint rounds.
    """
    bcs = [p for p in (bc_paths or []) if p and os.path.exists(p)]
    if not bcs:
        return
    try:
        nworkers = int(workers) if workers else 1
    except (TypeError, ValueError):
        nworkers = 1
    if nworkers > 1 and len(bcs) > 1:
        with concurrent.futures.ThreadPoolExecutor(
                max_workers=min(nworkers, len(bcs))) as ex:
            list(ex.map(_get_bc_analysis, bcs))
    else:
        for p in bcs:
            _get_bc_analysis(p)


def _copy_dead_funcs(funcs):
    return {
        name: (list(param_names),
               {p: list(plist) for p, plist in uses.items()})
        for name, (param_names, uses) in (funcs or {}).items()
    }


def _analyze_bc(path):
    """Return {func_name: (param_names, use_descriptors)} for one .gt.bc.

    use_descriptors maps each param name to a list of uses, each either
    ("other", None, None) or ("call", callee_name, arg_index).
    The bc is disassembled, debug-stripped and run through
    mem2reg,dce so O0 store/load chains collapse to direct SSA uses.
    Results come from the shared A1 per-bitcode cache.
    """
    bundle = _get_bc_analysis(path)
    if bundle is None:
        return {}
    return _copy_dead_funcs(bundle.dead_funcs)

def build_dead_map(bc_paths, workers=8):
    """{func_name: sorted dead param indices} from GT bitcode files."""
    bcs = [p for p in (bc_paths or []) if p and os.path.exists(p)]
    per_func = collections.defaultdict(list)  # name -> [(param_names, uses)]
    if bcs:
        _prewarm_bc_analysis(bcs, workers)
        for path in bcs:
            res = _analyze_bc(path)
            for name, val in res.items():
                per_func[name].append(val)
    # candidate dead sets per definition entry, then transitive closure
    # over call-arg uses across the case.
    entries = []  # (name, param_names, uses)
    for name, defs in per_func.items():
        for param_names, uses in defs:
            entries.append((name, param_names, uses))
    dead = {name: set() for name in per_func}

    def param_index(param_names, pname):
        try:
            return param_names.index(pname)
        except ValueError:
            return -1

    for _round in range(len(entries) + 3):
        changed = False
        for name, param_names, uses in entries:
            cur = set()
            for pname, plist in uses.items():
                idx = param_index(param_names, pname)
                if idx < 0:
                    continue
                if all(kind == "call" and ci in dead.get(callee, set())
                       for (kind, callee, ci) in plist):
                    cur.add(idx)
            # intersect across duplicate definitions of the same name
            if dead[name] != (dead[name] | cur) or (name not in dead):
                pass
            merged = dead[name] | cur
            # duplicate entries: only indices dead in *every* entry stay;
            # handled by recomputing intersection below after the loop.
            if merged != dead[name]:
                dead[name] = merged
                changed = True
        if not changed:
            break
    # conservative merge for duplicates: keep indices dead in all entries;
    # iterate so callee sets used below are the intersected ones, not the
    # optimistic union computed above.
    final = {name: set(v) for name, v in dead.items()}
    for _round in range(4):
        new_final = {}
        for name, defs in per_func.items():
            sets = []
            for param_names, uses in defs:
                s = set()
                for pname, plist in uses.items():
                    idx = param_index(param_names, pname)
                    if idx < 0:
                        continue
                    if all(kind == "call" and ci in final.get(callee, set())
                           for (kind, callee, ci) in plist):
                        s.add(idx)
                sets.append(s)
            new_final[name] = set.intersection(*sets) if sets else set()
        if new_final == final:
            break
        final = new_final
    return {name: sorted(v) for name, v in final.items()}

def _merge_demanded_param_width_entries(per_file_results):
    """Merge per-bitcode param-width summaries into one map.

    ``per_file_results`` is a list of ``{func: {"param_types": [...],
    "widths": {idx: width}}}`` dicts.  An index is kept only when
    every definition of the name agrees on that parameter's type,
    has that parameter, and proves a demanded width below the type
    width; the merged width is the maximum over definitions, so a
    single definition demanding more bits vetoes the narrowing.
    """
    by_name = collections.defaultdict(list)
    for funcs in per_file_results or []:
        for name, info in (funcs or {}).items():
            by_name[name].append(info)
    out = {}
    for name, defs in by_name.items():
        idxs = set()
        for d in defs:
            idxs.update((d.get("widths") or {}).keys())
        entry = {}
        for idx in sorted(idxs):
            types = []
            widths = []
            ok = True
            for d in defs:
                pts = d.get("param_types") or []
                if idx >= len(pts):
                    ok = False
                    break
                types.append(pts[idx])
                w = (d.get("widths") or {}).get(idx)
                if w is None:
                    ok = False
                    break
                widths.append(w)
            if not ok or len(set(types)) != 1:
                continue
            W = int_bits(types[0])
            if W is None:
                continue
            w = max(widths) if widths else W
            if w < W:
                entry[idx] = w
        if entry:
            out[name] = entry
    return out

def _analyze_bc_param_widths(arg):
    """Per-bitcode ``{func: {"param_types", "widths"}}`` summary.

    ``arg`` is ``(path, callee_param_widths_snapshot)``.  The file is
    disassembled, debug-stripped and run through ``mem2reg,dce`` (the
    same normalization as ``_analyze_bc``, so O0 alloca spill chains
    collapse to direct SSA uses -- with the alloca tracing in
    ``demanded_bits_in_function`` as a second line of defence).  Each
    named integer parameter is tracked through
    ``demanded_bits_in_function``; its demanded width is the highest
    demanded bit (``mask.bit_length()``), capped at the type width.
    When the ``mem2reg`` run fails or a parameter has no name, the
    width is the full type width (no narrowing is ever claimed).
    """
    path, callee_widths = arg
    bundle = _get_bc_analysis(path)
    if bundle is None:
        return {}
    ok = bundle.opt_ok
    funcs = {}
    for name, params, body, vararg in bundle.width_funcs:
        param_types = [t for (t, _n) in params]
        widths = {}
        for idx, (ptype, pname) in enumerate(params):
            W = int_bits(ptype)
            if W is None:
                continue
            if not ok or not pname:
                widths[idx] = W
                continue
            masks = demanded_bits_in_function(
                body, {pname: W}, callee_param_widths=callee_widths)
            mask = masks.get(pname, 0) or 0
            widths[idx] = min(mask.bit_length(), W)
        funcs[name] = {
            "param_types": param_types,
            "widths": widths,
            "vararg": vararg,
        }
    return funcs

def build_demanded_param_widths(bc_paths, workers=8):
    """``{func_name: {param_idx: demanded_bits}}`` from GT bitcode.

    Only indices proven narrower than their type in *every* GT
    definition of the name are returned (see
    ``_merge_demanded_param_width_entries``); a name with no
    definition in ``bc_paths`` (a pure external declaration) never
    appears.  ``demanded_bits_in_function`` treats a call argument
    as demanding the callee parameter's proven width when known
    (full width otherwise), so re-scanning with the previous round's
    map as the snapshot propagates narrowings transitively (e.g.
    ``strmode`` passing its mode to ``ftypelet``, which masks it).
    Each round's map is a sound over-approximation given the
    previous round's, whether or not the fixpoint has converged.
    """
    bcs = [p for p in (bc_paths or []) if p and os.path.exists(p)]
    if not bcs:
        return {}
    _prewarm_bc_analysis(bcs, workers)
    snapshot = {}
    try:
        nworkers = int(workers) if workers else 0
    except (TypeError, ValueError):
        nworkers = 0
    ex = None
    if nworkers > 1 and len(bcs) > 1:
        try:
            ex = concurrent.futures.ProcessPoolExecutor(
                max_workers=nworkers)
        except Exception:
            ex = None
    try:
        for _round in range(4):
            args = [(p, snapshot) for p in bcs]
            per_file = None
            if ex is not None:
                try:
                    per_file = list(ex.map(
                        _analyze_bc_param_widths, args))
                except Exception:
                    per_file = None
            if per_file is None:
                per_file = [_analyze_bc_param_widths(a) for a in args]
            merged = _merge_demanded_param_width_entries(per_file)
            if merged == snapshot:
                break
            snapshot = merged
    finally:
        if ex is not None:
            try:
                ex.shutdown(wait=True)
            except Exception:
                pass
    return snapshot

def apply_fix2(gt_text, li_text, pair_func, dead_map, demanded_param_widths=None):
    """Project dead callee params out of both modules.  Returns texts+stats.

    When ``demanded_param_widths`` is given, GT-verified
    narrowed-parameter width projection (``apply_fix2_width``) runs
    first; it preserves parameter positions, so the dead-parameter
    indices below still refer to the same slots.
    """
    stats = collections.Counter()
    if demanded_param_widths:
        gt_text, li_text, wstats = apply_fix2_width(
            gt_text, li_text, pair_func, demanded_param_widths)
        stats.update(wstats)
    gt_declares, gt_defines = header_map(gt_text)
    li_declares, _li_defines = header_map(li_text)
    gt_lines = gt_text.splitlines()
    li_lines = li_text.splitlines()
    li_sites = find_call_sites(li_lines)
    gt_sites = find_call_sites(gt_lines)
    by_callee_li = collections.defaultdict(list)
    for idx, site in li_sites:
        by_callee_li[site["name"]].append((idx, site))
    by_callee_gt = collections.defaultdict(list)
    for idx, site in gt_sites:
        by_callee_gt[site["name"]].append((idx, site))

    for callee in sorted(dead_map):
        if callee == pair_func or callee in gt_defines:
            continue
        dead_idx = dead_map[callee]
        if not dead_idx:
            continue
        gh = gt_declares.get(callee)
        lh = li_declares.get(callee)
        if gh is None or lh is None or gh["vararg"]:
            continue
        sites = by_callee_li.get(callee, [])
        if not sites:
            continue
        projected = []
        for pos in dead_idx:
            if pos >= len(gh["params"]):
                continue
            ok = True
            for _idx, site in sites:
                if pos >= len(site["args"]):
                    ok = False
                    break
                _t, val = parse_typed_operand(site["args"][pos])
                if not is_zero_value(val):
                    ok = False
                    break
            if ok:
                projected.append(pos)
        if not projected:
            continue
        drop = set(projected)
        # rewrite declares in both modules
        for lines, declares in ((gt_lines, gt_declares), (li_lines, li_declares)):
            h = declares[callee]
            new_h = dict(h)
            new_h["params"] = [p for j, p in enumerate(h["params"]) if j not in drop]
            di = find_declare_line(lines, callee)
            if di >= 0:
                lines[di] = cv2.format_header(new_h)
        # rewrite call sites in both modules
        for lines, cmap in ((gt_lines, by_callee_gt), (li_lines, by_callee_li)):
            for idx, site in cmap.get(callee, []):
                kept = [a for j, a in enumerate(site["args"]) if j not in drop]
                lines[idx] = rebuild_call(site, kept)
        stats["fix2_callees"] += 1
        stats["fix2_params_projected"] += len(projected)
        stats[f"fix2_proj_{callee}"] = len(projected)
    return "\n".join(gt_lines) + "\n", "\n".join(li_lines) + "\n", dict(stats)

def _collect_def_rhs(text):
    """``{ssa_token: rhs}`` for every simple SSA definition in text."""
    out = {}
    for line in text.splitlines():
        core = strip_all_metadata(strip_comment(line))
        m = re.match(r'\s*(%("[^"]+"|[^\s=]+))\s*=\s*(.+)$', core)
        if m:
            out[m.group(1)] = m.group(3).strip()
    return out

def _literal_fits_width(val, width, limit_bits):
    n = parse_int_literal(val) if re.fullmatch(
        r"-?(0[xX][0-9a-fA-F]+|\d+)", val or "") else None
    if n is None:
        return False
    return (n & ((1 << width) - 1)) & ~((1 << limit_bits) - 1) == 0

def _arg_is_narrowed_or_masked(val, typ, d, def_rhs):
    """True when a lifted ``iW`` argument is provably the low ``d``
    bits of its source: a fitting constant, a ``zext``/``sext`` (whose
    low ``min(srcw, d)`` bits are the source's, so every demanded bit
    is preserved), or an ``and`` with a constant fitting in ``d``
    bits.  Anything else (a plain full-width value, an unknown SSA,
    a complex expression) is not narrowed evidence.

    The ``zext``/``sext`` source width is not required to equal ``d``:
    a ``zext i8 -> i32`` argument truncated to ``i2`` still carries
    the same two demanded bits, which is exactly what the small
    ``d == 2`` projection on ``mbsnwidth`` needs.
    """
    W = int_bits(typ)
    if W is None:
        return False
    val = (val or "").strip()
    if re.fullmatch(r"-?(0[xX][0-9a-fA-F]+|\d+)", val):
        return _literal_fits_width(val, W, d)
    # inline const-expr forms: zext/sext (iN %x to iW) / and (iW %x, C)
    m = re.fullmatch(r"(zext|sext)\s*\(\s*i(\d+)\s+.+?\s+to\s+i\d+\s*\)", val)
    if m:
        return True
    m = re.fullmatch(r"and\s*\(\s*i\d+\s+.+?,\s*(-?(?:0[xX][0-9a-fA-F]+|\d+))\s*\)", val)
    if m:
        return _literal_fits_width(m.group(1), W, d)
    if not val.startswith("%"):
        return False
    rhs = def_rhs.get(val)
    if rhs is None:
        return False
    m = re.match(r"(zext|sext)(?:\s+nneg)?\s+i(\d+)\s+\S+\s+to\s+i(\d+)\s*$", rhs)
    if m and int(m.group(3)) == W:
        return True
    m = re.match(r"and\s+(?:nuw\s+|nsw\s+)*i(\d+)\s+(.+?),\s*(.+?)\s*$", rhs)
    if m and int(m.group(1)) == W:
        for operand in (m.group(2).strip(), m.group(3).strip()):
            if re.fullmatch(r"-?(0[xX][0-9a-fA-F]+|\d+)", operand) and \
                    _literal_fits_width(operand, W, d):
                return True
    return False

def _trunc_insertable_value(val):
    """Values a ``trunc`` insertion can take directly as its operand:
    an SSA token, an integer literal, or undef/poison/zeroinitializer.
    Complex constant expressions are rejected (the callee is then
    left unprojected rather than risking invalid IR).
    """
    val = (val or "").strip()
    if val.startswith("%"):
        return True
    if re.fullmatch(r"-?(0[xX][0-9a-fA-F]+|\d+)", val):
        return True
    return val in ("undef", "poison", "zeroinitializer")

def apply_fix2_width(gt_text, li_text, pair_func, demanded_param_widths):
    """Project GT-verified narrowed callee parameters ``iW -> i{d}``.

    For a callee ``@foo`` that is only *declared* (not defined) in
    both pair modules, is non-vararg, and whose GT definitions all
    prove (``demanded_param_widths``, see
    ``build_demanded_param_widths``) that integer parameter ``j``
    (``iW``) demands only ``d < W`` bits (any ``1 <= d < W``, e.g.
    the ``d == 2`` flags of ``mbsnwidth``), and where every lifted
    (tgt) call-site argument for ``j`` is provably narrowed/masked
    (``_arg_is_narrowed_or_masked``): rewrite the declaration to
    ``i{d}`` in both modules and truncate the argument at every
    call site in both modules.  Soundness rests on the GT proof --
    the real callee cannot observe bits at/above ``d`` -- plus the
    tgt-side narrowing evidence that the lifted argument carries the
    same low ``d`` bits.  Any doubt (a fitting failure on either
    side, a non-insertable argument, a defined-in-gt callee, an
    external callee with no GT definition) leaves that parameter
    untouched.  The ``i{d}`` truncation is deliberately exact: using
    a wider ``i8``/``i16`` would keep differing high bits and Alive2
    could not equate the (opaque) external call arguments.
    """
    stats = collections.Counter()
    if not demanded_param_widths:
        return gt_text, li_text, dict(stats)
    gt_declares, gt_defines = header_map(gt_text)
    li_declares, _li_defines = header_map(li_text)
    gt_lines = gt_text.splitlines()
    li_lines = li_text.splitlines()
    li_def_rhs = _collect_def_rhs(li_text)

    for callee in sorted(demanded_param_widths):
        if callee == pair_func or callee in gt_defines:
            continue
        widths_map = demanded_param_widths.get(callee) or {}
        if not widths_map:
            continue
        gh = gt_declares.get(callee)
        lh = li_declares.get(callee)
        if gh is None or lh is None or gh["vararg"] or lh["vararg"]:
            continue
        if len(gh["params"]) != len(lh["params"]):
            continue
        gt_sites = [(i, s) for i, s in find_call_sites(gt_lines)
                    if s["name"] == callee]
        li_sites = [(i, s) for i, s in find_call_sites(li_lines)
                    if s["name"] == callee]
        if not li_sites:
            continue
        projected = []  # (idx, type, new_type)
        for j in sorted(widths_map):
            d = widths_map[j]
            if not isinstance(d, int) or d < 1 or j >= len(gh["params"]):
                continue
            gt_type = gh["params"][j][0]
            W = int_bits(gt_type)
            if W is None or lh["params"][j][0] != gt_type or d >= W:
                continue
            ok = True
            for _idx, site in li_sites:
                if j >= len(site["args"]):
                    ok = False
                    break
                t, val = parse_typed_operand(site["args"][j])
                if t != gt_type or not _trunc_insertable_value(val) or not \
                        _arg_is_narrowed_or_masked(val, t, d, li_def_rhs):
                    ok = False
                    break
            if not ok:
                continue
            for _idx, site in gt_sites:
                if j >= len(site["args"]):
                    ok = False
                    break
                t, val = parse_typed_operand(site["args"][j])
                if t != gt_type or not _trunc_insertable_value(val):
                    ok = False
                    break
            if ok:
                projected.append((j, gt_type, f"i{d}"))
        if not projected:
            continue
        # rewrite call sites (bottom-up per module so indices hold)
        for lines, sites in ((gt_lines, gt_sites), (li_lines, li_sites)):
            existing = set(re.findall(r'%("[^"]+"|[A-Za-z0-9_.$-]+)',
                                      "\n".join(lines)))
            ctr = [0]

            def _fresh(existing=existing, ctr=ctr):
                while True:
                    ctr[0] += 1
                    name = f"_v2btrunc{ctr[0]}"
                    if name not in existing:
                        existing.add(name)
                        return "%" + name

            for idx, site in sorted(sites, key=lambda x: -x[0]):
                inserts = []
                new_args = list(site["args"])
                for (j, _gt_type, new_type) in projected:
                    t, val = parse_typed_operand(site["args"][j])
                    val = (val or "").strip()
                    if val.startswith("%"):
                        fr = _fresh()
                        inserts.append(
                            f"{site['indent']}{fr} = trunc {t} {val} to {new_type}")
                        new_args[j] = f"{new_type} {fr}"
                    elif re.fullmatch(r"-?(0[xX][0-9a-fA-F]+|\d+)", val):
                        n = parse_int_literal(val)
                        new_args[j] = f"{new_type} {wrap_int_text(n, int(new_type[1:]))}"
                    else:  # undef / poison / zeroinitializer (validated)
                        new_args[j] = f"{new_type} {val}"
                lines[idx:idx + 1] = inserts + [rebuild_call(site, new_args)]
        # rewrite declarations in both modules (re-find: lines moved)
        proj_by_idx = {j: nt for (j, _t, nt) in projected}
        for lines in (gt_lines, li_lines):
            di = find_declare_line(lines, callee)
            if di < 0:
                continue
            h = cv2.parse_header(lines[di])
            if h is None:
                continue
            new_h = dict(h)
            new_h["params"] = [
                (proj_by_idx.get(j, ptype), pname)
                for j, (ptype, pname) in enumerate(h["params"])]
            lines[di] = cv2.format_header(new_h)
        stats["fix2w_callees"] += 1
        stats["fix2w_params_projected"] += len(projected)
        stats[f"fix2w_proj_{callee}"] = len(projected)
    return "\n".join(gt_lines) + "\n", "\n".join(li_lines) + "\n", dict(stats)

def _adapt_arg(ltype, lvalue, gtype, inserts, indent, ctr):
    """Adapt one lifted argument to the GT type.  Returns new arg text
    or None when unsafe.  ``ctr`` is a one-element list counter for
    fresh SSA names; temporaries are appended to ``inserts``."""
    if ltype == gtype:
        return f"{gtype} {lvalue}"
    lval = (lvalue or "").strip()
    ln = parse_int_literal(lval) if re.fullmatch(r"-?(0[xX][0-9a-fA-F]+|\d+)", lval or "") else None
    lbits, gbits = int_bits(ltype), int_bits(gtype)

    def fresh_tmp():
        ctr[0] += 1
        return f"%_v2barg{ctr[0]}"

    # int -> int
    if lbits is not None and gbits is not None:
        if ln is not None:
            return f"{gtype} {wrap_int_text(ln, gbits)}"
        if lbits > gbits:
            t = fresh_tmp()
            inserts.append(f"{indent}{t} = trunc {ltype} {lval} to {gtype}")
            return f"{gtype} {t}"
        t = fresh_tmp()
        inserts.append(f"{indent}{t} = zext {ltype} {lval} to {gtype}")
        return f"{gtype} {t}"
    # int -> ptr
    if gtype == "ptr" and lbits is not None:
        if ln is not None:
            if ln == 0:
                return "ptr null"
            t = fresh_tmp()
            inserts.append(f"{indent}{t} = inttoptr i64 {wrap_int_text(ln, 64)} to ptr")
            return f"ptr {t}"
        cur, cur_ty = lval, ltype
        if lbits < 64:
            t = fresh_tmp()
            inserts.append(f"{indent}{t} = zext {ltype} {lval} to i64")
            cur, cur_ty = t, "i64"
        t = fresh_tmp()
        inserts.append(f"{indent}{t} = inttoptr {cur_ty} {cur} to ptr")
        return f"ptr {t}"
    # ptr -> int
    if ltype == "ptr" and gbits is not None:
        if lval == "null":
            return f"{gtype} 0"
        t = fresh_tmp()
        inserts.append(f"{indent}{t} = ptrtoint ptr {lval} to i64")
        cur = t
        if gbits < 64:
            t2 = fresh_tmp()
            inserts.append(f"{indent}{t2} = trunc i64 {cur} to {gtype}")
            cur = t2
        return f"{gtype} {cur}"
    # null -> ptr (ltype ptr handled above by equality; defensive)
    if gtype == "ptr" and lval == "null":
        return "ptr null"
    return None

def _zero_arg_text(gtype):
    if gtype == "ptr":
        return "ptr null"
    if is_int_type(gtype):
        return f"{gtype} 0"
    return f"{gtype} zeroinitializer"

def apply_fix1(li_text, gt_text):
    """Align lifted callee sites to GT declarations.

    Handles both return-void directions (lifted ``void`` vs GT value
    via a discard SSA, and lifted value vs GT ``void`` by dropping the
    result assignment and zero-replacing its uses) and, for vararg
    callees, adapts lifted tail arguments to the GT call-site tail
    types when they are unanimous per ordinal position.
    """
    stats = collections.Counter()
    gt_declares, _gt_defines = header_map(gt_text)
    li_declares, _li_defines = header_map(li_text)
    lines = li_text.splitlines()
    # Callee names are collected once, but call sites are re-parsed for
    # every callee: replacements insert temporaries, so precomputed
    # line indices would drift after the first rewritten callee.
    callee_names = sorted({site["name"] for _i, site in find_call_sites(lines)})
    ctr = [0]
    for callee in callee_names:
        by_callee = collections.defaultdict(list)
        for idx, site in find_call_sites(lines):
            by_callee[site["name"]].append((idx, site))
        gh = gt_declares.get(callee)
        lh = li_declares.get(callee)
        if gh is None or lh is None:
            continue
        # GT vararg tail types by ordinal position (unanimous only).
        gt_tail_types = {}
        if gh["vararg"]:
            tail_seen = {}
            gt_lines_cached = gt_text.splitlines()
            for _gi, gsite in find_call_sites(gt_lines_cached):
                if gsite["name"] != callee:
                    continue
                for oi, atext in enumerate(gsite["args"][len(gh["params"]):]):
                    tt, _tv = parse_typed_operand(atext)
                    if tt:
                        tail_seen.setdefault(oi, set()).add(tt)
            gt_tail_types = {oi: next(iter(s)) for oi, s in tail_seen.items()
                             if len(s) == 1}
        ret_void_flip = (gh["ret"] == "void") != (lh["ret"] == "void")
        tail_mismatch = False
        if gh["vararg"]:
            nf0 = len(gh["params"])
            for _idx, site in by_callee[callee]:
                for oi, atext in enumerate(site["args"][nf0:]):
                    tt = gt_tail_types.get(oi)
                    lt, _lv = parse_typed_operand(atext)
                    if tt and lt and lt != tt:
                        tail_mismatch = True
        if not ret_void_flip and not tail_mismatch:
            continue
        if gh["ret"] != lh["ret"] and not ret_void_flip:
            continue
        if is_aggregate_type(gh["ret"]) or any(
                is_aggregate_type(t) for (t, _n) in gh["params"]):
            continue
        if gh["vararg"] and not lh["vararg"] and lh["params"] and not ret_void_flip:
            continue
        gt_types = [t for (t, _n) in gh["params"]]
        # build adapted replacements for every call site first; abort
        # the whole callee if any site is unsafe.
        replacements = []  # (line_idx, [new lines])
        dropped_results = []  # (SSA token, lifted ret type)
        safe = True
        for idx, site in by_callee[callee]:
            inserts = []
            adapted = []
            args = site["args"]
            n_fixed = len(gt_types)
            pairs = []
            if gh["vararg"]:
                head = args[:n_fixed]
                tail = args[n_fixed:]
                if len(head) < n_fixed:
                    pairs = [(a, gt_types[k]) for k, a in enumerate(head)]
                    pad = [_zero_arg_text(t) for t in gt_types[len(head):]]
                else:
                    pairs = [(a, gt_types[k]) for k, a in enumerate(head)]
                    pad = []
                for atext, gtype in pairs:
                    ltype, lvalue = parse_typed_operand(atext)
                    if ltype is None:
                        safe = False
                        break
                    na = _adapt_arg(ltype, lvalue, gtype, inserts, site["indent"], ctr)
                    if na is None:
                        safe = False
                        break
                    adapted.append(na)
                if not safe:
                    break
                adapted.extend(pad)
                for oi, atext in enumerate(tail):
                    tt = gt_tail_types.get(oi)
                    if tt:
                        lt, lv = parse_typed_operand(atext)
                        if lt is None:
                            safe = False
                            break
                        if lt != tt:
                            na = _adapt_arg(lt, lv, tt, inserts,
                                            site["indent"], ctr)
                            if na is None:
                                safe = False
                                break
                            adapted.append(na)
                            stats["fix1_vararg_tail_adapted"] += 1
                            continue
                    adapted.append(atext)
                if not safe:
                    break
                stats["fix1_vararg_tail_kept"] += len(tail)
            else:
                for k, gtype in enumerate(gt_types):
                    if k < len(args):
                        ltype, lvalue = parse_typed_operand(args[k])
                        if ltype is None:
                            safe = False
                            break
                        na = _adapt_arg(ltype, lvalue, gtype, inserts, site["indent"], ctr)
                        if na is None:
                            safe = False
                            break
                        adapted.append(na)
                    else:
                        adapted.append(_zero_arg_text(gtype))
                        stats["fix1_args_padded"] += 1
                if not safe:
                    break
                if len(args) > n_fixed:
                    stats["fix1_args_dropped"] += len(args) - n_fixed
            if not safe:
                break
            ctr[0] += 1
            discard = f"%_v2bign{ctr[0]}"
            # Preserve the original result SSA when the lifted call
            # has one: this stage is reached either with equal return
            # types (vararg-tail-only adaptation, e.g. ``dup_safer``)
            # or with a void->value flip where the lifted call has no
            # result and the discard SSA is required.  Replacing a
            # live result with the discard name left its uses
            # undefined, failed verification, and silently fell back
            # to the pre-fix1 text (L0_v2_copy).
            res_tok = site["result"] if site["result"] else discard
            cc = (gh["cc"] + " ") if gh.get("cc") else ""
            if gh["ret"] == "void":
                # Bare void call; the lifted result (if any) is dropped
                # and its later uses are zero-replaced below.
                if gh["vararg"]:
                    fntype = f"{gh['ret']} ({', '.join(gt_types + ['...'])})"
                else:
                    fntype = gh["ret"]
                new_line = (f"{site['indent']}{site['tail']}{site['kw']} "
                            f"{cc}{fntype} {site['callee_token']}({', '.join(adapted)})"
                            f"{site['suffix']}")
                if site["result"]:
                    dropped_results.append((site["result"], lh["ret"]))
            elif gh["vararg"]:
                fntype = f"{gh['ret']} ({', '.join(gt_types + ['...'])})"
                new_line = (f"{site['indent']}{res_tok} = {site['tail']}{site['kw']} "
                            f"{cc}{fntype} {site['callee_token']}({', '.join(adapted)})"
                            f"{site['suffix']}")
            else:
                new_line = (f"{site['indent']}{res_tok} = {site['tail']}{site['kw']} "
                            f"{cc}{gh['ret']} {site['callee_token']}({', '.join(adapted)})"
                            f"{site['suffix']}")
            stats["fix1_call_sites"] += 1
            stats["fix1_args_adapted"] += len(adapted)
            replacements.append((idx, inserts + [new_line]))
        if not safe or not replacements:
            if not safe:
                stats["fix1_skipped_unsafe"] += 1
            continue
        # rewrite the lifted declaration to the GT signature
        di = find_declare_line(lines, callee)
        if di >= 0:
            lines[di] = cv2.format_header(dict(gh, kind="declare"))
        # apply replacements from bottom to top so indices stay valid
        for idx, new_lines in sorted(replacements, key=lambda r: -r[0]):
            lines[idx:idx + 1] = new_lines
        for tok, typ in dropped_results:
            lit = _literal_for_type(typ)
            pat = re.compile(re.escape(tok) + r"(?![A-Za-z0-9_.$-])")
            lines = [pat.sub(lit, l) for l in lines]
            stats["fix1_void_results_dropped"] += 1
        stats["fix1_callees"] += 1
        stats[f"fix1_callee_{callee}"] = len(replacements)
    return "\n".join(lines) + "\n", dict(stats)

SSA_TOKEN_RE = r'%(?:"[^"]+"|[A-Za-z0-9_.$-]+)'

DEF_RE = re.compile(r'^(\s*)(' + SSA_TOKEN_RE + r')\s*=\s*(.*)$')

PTRTOINT_CONST_RE = re.compile(
    r'^ptrtoint\s*\(\s*ptr\s+(.+?)\s+to\s+i64\s*\)$')

PTRTOINT_RE = re.compile(r'^ptrtoint\s+ptr\s+(.+?)\s+to\s+i64$')

INTOPT_RE = re.compile(r'^inttoptr\s+i64\s+(.+?)\s+to\s+ptr$')

def _operand_ptr(tok, ptr_of):
    """Ptr token for an i64 operand known to carry a pointer, or None."""
    t = (tok or "").strip()
    if t in ("0", "null", "zeroinitializer"):
        return "null"
    if t.startswith("%"):
        return ptr_of.get(t)
    if t.startswith("@"):
        return t
    m = PTRTOINT_CONST_RE.match(t)
    if m:
        inner = m.group(1).strip()
        if inner.startswith("%"):
            return ptr_of.get(inner)
        return inner  # @global or null
    return None

def _parse_select_i64(rhs):
    m = re.match(r'^select\s+(?:(?:nsz|nnan|ninf|arcp|contract|afn|reassoc)\s+)*'
                 r'i1\s+(.+?),\s*i64\s+(.+?),\s*i64\s+(.+)$', rhs)
    return m.groups() if m else None

def _parse_phi_i64(rhs):
    m = re.match(r'^phi\s+i64\s+(.*)$', rhs)
    if not m:
        return None
    pairs = re.findall(r'\[\s*([^,\]]+?)\s*,\s*([^\]]+?)\s*\]', m.group(1))
    if not pairs:
        return None
    return [(v.strip(), l.strip()) for (v, l) in pairs]

def _parse_addsub_i64(rhs):
    m = re.match(r'^(add|sub)(?:\s+(?:nuw|nsw|exact|disjoint|nneg))*\s+'
                 r'i64\s+(.+?),\s*(.+)$', rhs)
    return m.groups() if m else None

def _parse_icmp_i64(rhs):
    m = re.match(r'^icmp\s+(eq|ne)\s+i64\s+(.+?),\s*(.+)$', rhs)
    return m.groups() if m else None

def apply_ptr_lift(li_text):
    """Recover ptr-typed values for ptrtoint-derived i64 chains."""
    stats = collections.Counter()
    lines = li_text.splitlines()
    # locate the single define body
    def_start = def_end = -1
    pair_func = None
    for i, line in enumerate(lines):
        s = line.strip()
        if s.startswith("define "):
            h = cv2.parse_header(line)
            pair_func = h["name"] if h else None
            def_start = i
            break
    if def_start < 0:
        return li_text, dict(stats)
    for j in range(def_start + 1, len(lines)):
        if lines[j].strip() == "}":
            def_end = j
            break
    if def_end < 0:
        return li_text, dict(stats)
    stats["inttoptr_before"] = li_text.count("inttoptr")

    # collect definitions inside the body: idx -> (indent, result, rhs)
    defs = {}
    all_ssa = set()
    for i in range(def_start + 1, def_end):
        core = strip_comment(lines[i])
        m = DEF_RE.match(core)
        if m:
            indent, result, rhs = m.group(1), m.group(2), m.group(3).strip()
            defs[i] = (indent, result, rhs)
            all_ssa.add(result)
        for mm in re.finditer(SSA_RE, core):
            all_ssa.add(mm.group(0))

    # seed ptr_of with genuinely ptr-typed SSA values
    ptr_of = {}
    header = cv2.parse_header(lines[def_start])
    if header:
        for ptype, pname in header["params"]:
            if ptype == "ptr" and pname:
                ptr_of[pname] = pname
    for idx, (_indent, result, rhs) in defs.items():
        if rhs.startswith("alloca") or rhs.startswith("getelementptr"):
            ptr_of[result] = result
        elif re.match(r'^load\s+ptr\b', rhs):
            ptr_of[result] = result
        elif re.match(r'^(?:select|phi)\b.*\bptr\b', rhs) and "i64" not in rhs.split(",")[0]:
            # ptr-typed select/phi: first operand type token is ptr
            if re.match(r'^(select\s+(?:\S+\s+)*i1\s+\S+,\s*ptr|phi\s+ptr)\b', rhs):
                ptr_of[result] = result
        elif "call " in rhs or rhs.startswith("tail call") or rhs.startswith("call"):
            cm = CALLEE_RE.search(rhs)
            if cm:
                toks = cp.split_ws_top(rhs[:cm.start()])
                type_toks = [t for t in toks if t not in ("tail", "musttail", "notail", "call")
                             and not t.startswith("%")]
                if type_toks and type_toks[-1] == "ptr":
                    ptr_of[result] = result

    fresh_ctr = [0]

    def fresh_name(base):
        clean = re.sub(r"[^A-Za-z0-9_.$-]", "_", base.lstrip("%"))
        while True:
            fresh_ctr[0] += 1
            # NB: names derived from purely numeric SSAs (`%1` ->
            # `%1.v2bptr1`) are invalid LLVM (unnamed values must be
            # bare numbers); always prefix with a letter.
            cand = f"%v2bptr{fresh_ctr[0]}_{clean}"
            if cand not in all_ssa:
                all_ssa.add(cand)
                return cand

    inserts_before = collections.defaultdict(list)  # line idx -> [lines]

    # Load lift: a `load i64` whose result reaches an inttoptr sink
    # only through pointer-liftable i64 defs (select/phi/add/sub/icmp)
    # and has no other use is really a pointer load that NotDec emitted
    # at register width (e.g. `load i64, ptr @stdout` where GT loads a
    # ptr).  We insert a parallel `load ptr` of the same address just
    # before it and seed ptr_of with the fresh name, instead of
    # rewriting the original load in place: rewriting would leave the
    # original i64 chain type-invalid (e.g. `inttoptr i64 %ptrval`),
    # while a parallel load keeps every original line valid and the
    # dead i64 chain is removed by the final instcombine,dce anyway.
    # Any other use (store/call/ret/other defs) disqualifies the
    # candidate, so genuinely integer loads are never touched.

    def _def_kind(rhs):
        if INTOPT_RE.match(rhs):
            return "inttoptr"
        if _parse_select_i64(rhs):
            return "select"
        if _parse_phi_i64(rhs):
            return "phi"
        if _parse_addsub_i64(rhs):
            return "addsub"
        if _parse_icmp_i64(rhs):
            return "icmp"
        return "other"

    _kinds = {}
    _uses = collections.defaultdict(list)  # ssa -> [kind|'external']
    _preds = collections.defaultdict(set)  # result -> operands (eligible defs)
    for _idx, (_ind, _res, _rhs) in defs.items():
        _k = _def_kind(_rhs)
        _kinds[_res] = _k
        _ops = [mm.group(0) for mm in re.finditer(SSA_RE, _rhs)]
        for _op in _ops:
            _uses[_op].append(_k)
        # Pointer-relevant reverse edges only: select follows its two
        # branch values (never the i1 condition), phi follows incoming
        # values (never block labels), add/sub follow both operands,
        # and icmp is not followed (a comparison result is i1 and its
        # operands do not carry pointer provenance into inttoptr).
        if _k == "select":
            _sel = _parse_select_i64(_rhs)
            if _sel:
                for _sub in _sel[1:]:
                    _preds[_res].update(
                        mm.group(0) for mm in re.finditer(SSA_RE, _sub))
        elif _k == "phi":
            for _v, _lbl in (_parse_phi_i64(_rhs) or []):
                _preds[_res].update(
                    mm.group(0) for mm in re.finditer(SSA_RE, _v))
        elif _k == "addsub":
            _ad = _parse_addsub_i64(_rhs)
            if _ad:
                for _sub in _ad[1:]:
                    _preds[_res].update(
                        mm.group(0) for mm in re.finditer(SSA_RE, _sub))
    for _li in range(def_start + 1, def_end):
        if _li in defs:
            continue
        for mm in re.finditer(SSA_RE, strip_comment(lines[_li])):
            _uses[mm.group(0)].append("external")
    # SSA names that can reach an inttoptr operand via eligible defs:
    # start at each inttoptr operand and follow the reverse closure
    # result -> operands (``_preds``), never forward along uses.
    _reaches = set()
    _frontier = []
    for _idx, (_ind, _res, _rhs) in defs.items():
        if _kinds[_res] == "inttoptr":
            _m = INTOPT_RE.match(_rhs)
            if _m:
                _frontier.append(_m.group(1).strip())
    while _frontier:
        _x = _frontier.pop()
        if _x in _reaches:
            continue
        _reaches.add(_x)
        _frontier.extend(_preds.get(_x, ()))
    # Store lift for lifted load slots: a parallel ``load ptr`` from a
    # slot that was stored as ``i64 ptrtoint(ptr %src)`` still reads
    # bare integer bits back, so Alive2 loses the pointer provenance
    # (block identity) of the stored value -- fatal when the loaded
    # pointer is an indirect-call callee/argument (dirfirst_check).
    # When every store to the slot stores a direct ``ptrtoint`` of a
    # pointer and the slot pointer never escapes (only load/store
    # uses), rewrite those stores to ``store ptr %src`` so the lifted
    # load recovers the stored pointer with its provenance intact.
    _ptrtoint_src = {}
    for _i2, _res2, _r2 in defs.values():
        _pm2 = PTRTOINT_RE.match(_r2.strip())
        if _pm2:
            _inner2 = _pm2.group(1).strip()
            if re.fullmatch(r'(%("[^"]+"|[A-Za-z0-9_.$-]+)|@("[^"]+"|[A-Za-z0-9_.$-]+))',
                            _inner2):
                _ptrtoint_src[_res2] = _inner2
    _store_rewrites = {}  # line idx -> rewritten store line
    _slot_qualified = {}

    def _global_declared_ptr(slot_tok):
        """True when ``slot_tok`` is explicitly declared with ptr contents.

        Strip comments first and parse only the global definition header:
        optional linkage/qualifier tokens, then the ``global`` keyword and
        an immediately following ``ptr`` type.  A string initializer such
        as ``c"global ptr"`` or a ``constant`` array definition must never
        match.
        """
        pat = re.compile(
            r'^\s*' + re.escape(slot_tok) + r'\s*=\s*(.*)$')
        qual_re = re.compile(
            r'^(?:private|internal|available_externally|linkonce_odr|'
            r'linkonce|weak_odr|weak|common|appending|extern_weak|'
            r'external|dso_local|dso_preemptable|default|hidden|'
            r'protected|dllimport|dllexport|local_unnamed_addr|'
            r'unnamed_addr|externally_initialized|'
            r'thread_local(?:\s*\([^)]*\))?|'
            r'addrspace\(\s*\d+\s*\))\s+')
        for _line in lines:
            _core = strip_comment(_line).strip()
            _m = pat.match(_core)
            if not _m:
                continue
            _rest = _m.group(1).strip()
            while True:
                _qm = qual_re.match(_rest)
                if not _qm:
                    break
                _rest = _rest[_qm.end():].lstrip()
            if re.match(r'^global\s+ptr(?![A-Za-z0-9_.$-])', _rest):
                return True
        return False

    # GT wrapper parameters emitted by CanonContext._build_wrapper
    # (``%gt_argN``) are authoritative source-level pointer arguments,
    # unlike lifter-generated ``ptr`` guesses or arbitrary local
    # slots.  Loads through them (and through GEP/casts/ptr loads
    # derived from them, or through a global explicitly declared
    # ``global ptr``) are struct/heap pointer-slot loads whose pointer
    # provenance must be preserved.  A local alloca/spill slot or an
    # untrusted pointer parameter still needs positive proof from its
    # pointer stores (the 62d3464 guard).
    _header_ptr_params = set()
    if header:
        for _ptype, _pname in header["params"]:
            if _ptype == "ptr" and _pname:
                _header_ptr_params.add(_pname)
    _def_rhs = {_r: _rhs for (_i, (_ind, _r, _rhs)) in defs.items()}
    _ptr_operand_re = re.compile(
        r'\bptr\s+((?:%|@)(?:"[^"]+"|[A-Za-z0-9_.$-]+))')

    def _is_trusted_ptr_slot(tok):
        """Positive proof that ``tok`` is a GT/external pointer object.

        Roots are ``%gt_argN`` wrapper pointer parameters and globals
        explicitly declared ``global ptr``; GEP/cast/typed-``load ptr``
        derivations keep the same provenance.  No local alloca or
        arbitrary lifter parameter qualifies without a provable
        pointer store.
        """
        if not tok:
            return False
        _stack = [tok]
        _visited = set()
        while _stack:
            _cur = _stack.pop()
            if not _cur or _cur in _visited:
                continue
            _visited.add(_cur)
            if _cur.startswith("@"):
                if _global_declared_ptr(_cur):
                    return True
                continue
            if (_cur in _header_ptr_params
                    and re.fullmatch(r'%gt_arg\d+', _cur)):
                return True
            _rhs = _def_rhs.get(_cur)
            if _rhs is None:
                continue
            _rhs = _rhs.strip()
            if re.match(
                    r'^(?:getelementptr|bitcast|addrspacecast|freeze)\b',
                    _rhs):
                _m = _ptr_operand_re.search(_rhs)
                if _m:
                    _stack.append(_m.group(1))
                continue
            if re.match(r'^load\s+(?:(?:volatile|atomic)\s+)*ptr\b', _rhs):
                _m = re.search(
                    r',\s*ptr\s+((?:%|@)(?:"[^"]+"|[A-Za-z0-9_.$-]+))', _rhs)
                if _m:
                    _stack.append(_m.group(1))
                continue
        return False

    # --- Real basic-block CFG for B1 ---------------------------------
    # A call argument referencing the slot or one of its aliases may
    # mutate the pointed-to memory.  Textual line order is not enough
    # (branches can place a later block before the load and loops can
    # return to an earlier load), so parse the function's block labels
    # and successor labels and check true CFG reachability to every
    # lifted load of the slot.
    _label_def_re = re.compile(
        r'^\s*((?:[A-Za-z0-9_.$-]+|"[^"]+"))\s*:(.*)$')
    # Any line in the block (not only recognized terminator prefixes)
    # may carry successor label references: multi-line ``invoke``
    # continuations, SSA-assigned ``catchswitch`` / ``callbr``,
    # ``switch``, ``catchret``, ``cleanupret``, ``indirectbr``.  Text is
    # comment-stripped and string-masked first so inline asm or metadata
    # strings containing ``label %X`` never create phantom edges.
    _label_ref_re = re.compile(
        r'\blabel\s+(%(?:"(?:[^"\\]|\\.)*"|[^\s,\]\)]+))')

    def _norm_label(tok):
        _t = tok.strip()
        if _t.startswith("%"):
            _t = _t[1:]
        if _t.startswith('"') and _t.endswith('"'):
            _t = _t[1:-1]
        return _t

    _block_labels = []
    _block_lines = []
    _line_block = {}
    _cur_block = None
    for _li in range(def_start + 1, def_end):
        _core = strip_comment_and_mask_strings(lines[_li]).strip()
        _lm = _label_def_re.match(_core)
        if _lm:
            _cur_block = len(_block_labels)
            _block_labels.append(_norm_label(_lm.group(1)))
            _block_lines.append([])
            _line_block[_li] = _cur_block
            # Same-line label + instruction (``M: br label %L``):
            # keep the instruction in the block just opened so its
            # terminator edges are parsed too.
            _core = _lm.group(2).strip()
            if not _core:
                continue
        if not _core:
            if _cur_block is not None:
                _line_block[_li] = _cur_block
            continue
        if _cur_block is None:
            # Defensive: implicit entry block before the first label.
            _cur_block = len(_block_labels)
            _block_labels.append("")
            _block_lines.append([])
        _line_block[_li] = _cur_block
        _block_lines[_cur_block].append((_li, _core))
    _label_to_block = {}
    for _bid, _lbl in enumerate(_block_labels):
        _label_to_block.setdefault(_lbl, _bid)
    _succ = {}
    for _bid, _blines in enumerate(_block_lines):
        _edge_labels = set()
        # Join the comment-stripped, string-masked lines of the block so
        # a terminator split across lines (``br label`` / ``%L``) is
        # parsed as the same reference as its single-line spelling.
        _blk_text = " ".join(_core for _ln_idx, _core in _blines)
        for _m in _label_ref_re.finditer(_blk_text):
            _edge_labels.add(_norm_label(_m.group(1)))
        _succ[_bid] = {
            _label_to_block[_lbl]
            for _lbl in _edge_labels if _lbl in _label_to_block
        }
    _reach_succ_cache = {}

    def _reachable_from_successors(bid):
        if bid in _reach_succ_cache:
            return _reach_succ_cache[bid]
        _seen = set()
        _stack = list(_succ.get(bid, ()))
        while _stack:
            _x = _stack.pop()
            if _x in _seen:
                continue
            _seen.add(_x)
            _stack.extend(_succ.get(_x, ()))
        _reach_succ_cache[bid] = _seen
        return _seen

    def _call_reaches_any_load(call_idx, load_indices):
        if not load_indices:
            return False
        _cb = _line_block.get(call_idx)
        if _cb is None:
            return True
        _reach_succ = _reachable_from_successors(_cb)
        for _load_idx in load_indices:
            _lb = _line_block.get(_load_idx)
            if _lb is None:
                return True
            if _lb == _cb:
                if call_idx < _load_idx:
                    return True
                # Call after the load in textual order can still reach
                # it through a backedge returning to this block.
                if _lb in _reach_succ:
                    return True
            elif _lb in _reach_succ:
                return True
        return False

    # --- Bidirectional pointer alias closure for B2 ------------------
    _ptr_tok_group = r'(?:%|@)(?:"[^"]+"|[A-Za-z0-9_.$-]+)'
    _ptr_typed_re = re.compile(
        r'(?<![A-Za-z0-9_.$%@!\-])ptr'
        r'(?:\s+addrspace\(\s*\d+\s*\))?\s+(' + _ptr_tok_group + r')')
    _any_tok_re = re.compile(_ptr_tok_group)
    _int_op_re = re.compile(
        r'^(?:add|sub|mul|udiv|sdiv|urem|srem|shl|lshr|ashr|'
        r'and|or|xor|zext|sext|trunc)\b')
    _select_flags_re = re.compile(
        r'^select\s+(?:(?:nnan|ninf|nsz|arcp|contract|afn|reassoc|'
        r'fast|nuw|nsw|exact|disjoint|nneg)\s+)*')
    _ptr_type_re = re.compile(
        r'^ptr(?:\s+addrspace\(\s*\d+\s*\))?(?:\s|$)')

    def _tokens_in(text):
        return _any_tok_re.findall(text)

    def _ptr_tokens_in(text):
        return _ptr_typed_re.findall(text)

    def _is_ptr_type(text):
        return _ptr_type_re.match((text or "").strip()) is not None

    def _phi_incoming_values(rhs):
        _m = re.match(r'^phi\s+.*?\s+(.*)$', rhs)
        if not _m:
            return []
        _rest = _m.group(1)
        _vals = []
        _pos = 0
        _n = len(_rest)
        while _pos < _n:
            if _rest[_pos] != "[":
                _pos += 1
                continue
            _start = _pos + 1
            _j = _start
            _sq_depth = 1
            _par_depth = 0
            _in_str = False
            while _j < _n:
                _c = _rest[_j]
                if _in_str:
                    if _c == "\\" and _j + 1 < _n:
                        _j += 2
                        continue
                    if _c == '"':
                        _in_str = False
                elif _c == '"':
                    _in_str = True
                elif _c == "(":
                    _par_depth += 1
                elif _c == ")":
                    _par_depth = max(_par_depth - 1, 0)
                elif _par_depth == 0:
                    if _c == "[":
                        _sq_depth += 1
                    elif _c == "]":
                        _sq_depth -= 1
                        if _sq_depth == 0:
                            break
                _j += 1
            if _j >= _n:
                break
            _parts = split_top_level(_rest[_start:_j])
            if len(_parts) >= 2 and _parts[1].strip().startswith("%"):
                _vals.append(_parts[0].strip())
            _pos = _j + 1
        return _vals

    _adj = collections.defaultdict(set)
    _ptr_nodes = set()
    _int_nodes = set()
    if header:
        for _ptype, _pname in header["params"]:
            if not _pname:
                continue
            if _ptype == "ptr":
                _ptr_nodes.add(_pname)
            elif int_bits(_ptype) is not None:
                _int_nodes.add(_pname)

    def _mark_node(tok, is_ptr):
        if not tok:
            return
        if is_ptr:
            _ptr_nodes.add(tok)
        else:
            _int_nodes.add(tok)

    def _add_edge(tok_a, tok_b):
        if not tok_a or not tok_b or tok_a == tok_b:
            return
        _adj[tok_a].add(tok_b)
        _adj[tok_b].add(tok_a)

    def _connect(tok_res, res_is_ptr, tok_op, op_is_ptr):
        """Undirected alias edge result <-> operand with side tags."""
        _mark_node(tok_res, res_is_ptr)
        if not tok_op:
            return
        _mark_node(tok_op, op_is_ptr)
        _add_edge(tok_res, tok_op)

    for _i, (_ind, _res, _rhs) in defs.items():
        _r = strip_comment_and_mask_strings(_rhs).strip()
        if not _r:
            continue
        _mm = re.match(r'^([A-Za-z0-9_.]+)', _r)
        _mnem = _mm.group(1) if _mm else ""
        if _mnem == "getelementptr":
            for _t in _ptr_tokens_in(_r):
                _connect(_res, True, _t, True)
            _mark_node(_res, True)
        elif _mnem in ("bitcast", "addrspacecast"):
            _bm = re.match(
                r'^' + _mnem + r'\s+(.*?)\s+(' + _ptr_tok_group
                + r')\s+to\s+(.*)$', _r)
            if _bm:
                _src_ty, _op, _dst_ty = _bm.groups()
                _is_ptr = (_mnem == "addrspacecast"
                           or _is_ptr_type(_src_ty)
                           or _is_ptr_type(_dst_ty))
                _connect(_res, _is_ptr, _op, _is_ptr)
            else:
                _is_ptr = bool(_ptr_tokens_in(_r))
                for _t in _tokens_in(_r):
                    _connect(_res, _is_ptr, _t, _is_ptr)
            _mark_node(_res, _is_ptr)
        elif _mnem == "freeze":
            _fm = re.match(r'^freeze\s+(.*)$', _r)
            _rest = _fm.group(1) if _fm else ""
            _is_ptr = _is_ptr_type(_rest)
            for _t in _tokens_in(_rest):
                _connect(_res, _is_ptr, _t, _is_ptr)
            for _t in _ptr_tokens_in(_rest):
                _mark_node(_t, True)
            _mark_node(_res, _is_ptr)
        elif _mnem == "select":
            _rest = _select_flags_re.sub("", _r, count=1)
            _parts = split_top_level(_rest)
            if len(_parts) >= 3:
                _value_parts = _parts[1:3]
                _is_ptr = _is_ptr_type(_value_parts[0])
                for _vp in _value_parts:
                    for _t in _tokens_in(_vp):
                        _connect(_res, _is_ptr, _t, _is_ptr)
                    for _t in _ptr_tokens_in(_vp):
                        _mark_node(_t, True)
                _mark_node(_res, _is_ptr)
        elif _mnem == "phi":
            _is_ptr = _is_ptr_type(_r[len("phi"):])
            for _val in _phi_incoming_values(_r):
                for _t in _tokens_in(_val):
                    _connect(_res, _is_ptr, _t, _is_ptr)
                for _t in _ptr_tokens_in(_val):
                    _mark_node(_t, True)
            _mark_node(_res, _is_ptr)
        elif _mnem == "ptrtoint":
            _ops = _ptr_tokens_in(_r) or _tokens_in(_r)
            for _t in _ops:
                _connect(_res, False, _t, True)
            _mark_node(_res, False)
        elif _mnem == "inttoptr":
            _im = re.match(
                r'^inttoptr\s+\S+\s+(.*)\s+to\s+ptr'
                r'(?:\s+addrspace\(\s*\d+\s*\))?\s*(?:,.*)?$', _r)
            _src = _im.group(1) if _im else _r
            _ptoks = set(_ptr_tokens_in(_src))
            for _t in _tokens_in(_src):
                _connect(_res, True, _t, _t in _ptoks)
            _mark_node(_res, True)
        elif _int_op_re.match(_r):
            _ptoks = set(_ptr_tokens_in(_r))
            for _t in _tokens_in(_r):
                _connect(_res, False, _t, _t in _ptoks)
            _mark_node(_res, False)

    def _alias_closure(slot_tok):
        """Bidirectional pointer/integer aliases of ``slot_tok``.

        Graph nodes are SSA tokens and globals (literal constants and
        null/poison/undef are ignored), with an undirected edge between
        each definition result and its relevant value operands for
        getelementptr/bitcast/addrspacecast/freeze/select/phi ptr,
        ptrtoint/inttoptr and non-icmp/fcmp integer instructions.
        Pointer-side and integer-side nodes are tagged; BFS from
        ``slot_tok`` traverses edges in both directions, so select/phi
        arms and inttoptr chains recover their root slot and siblings.
        """
        _ptr_aliases = {slot_tok}
        _int_aliases = set()
        _seen = {slot_tok}
        _stack = [slot_tok]
        while _stack:
            _cur = _stack.pop()
            for _nxt in _adj.get(_cur, ()):
                if _nxt in _seen:
                    continue
                _seen.add(_nxt)
                _stack.append(_nxt)
        for _t in _seen:
            if _t == slot_tok:
                continue
            if _t in _ptr_nodes:
                _ptr_aliases.add(_t)
            elif _t in _int_nodes:
                _int_aliases.add(_t)
        return _ptr_aliases, _int_aliases

    # --- non-writing call allow-list for zero-store trusted slots ------
    # A call with no alias/integer-alias argument can still mutate
    # memory reachable through a trusted pointer slot (a wrapper
    # parameter or a declared ``global ptr`` object).  On a zero-store
    # trusted slot, conservatively reject when such a call can reach a
    # lifted load, unless the callee is known not to write user memory:
    # pure/read-only declarations or call-site attributes, LLVM debug
    # and lifetime intrinsics, or a direct call to ``@free``.
    _attr_groups = {}
    for _line in lines:
        _s = strip_comment_and_mask_strings(_line).strip()
        _am = re.match(r'^attributes\s+#(\d+)\s*=\s*\{(.*)\}\s*$', _s)
        if _am:
            _attr_groups[_am.group(1)] = _am.group(2)

    def _attrs_are_nonwriting(_text):
        if not _text:
            return False
        if re.search(
                r'(?<![A-Za-z0-9_.$-])(?:readonly|readnone)'
                r'(?![A-Za-z0-9_.$-])', _text):
            return True
        for _mm in re.finditer(
                r'(?<![A-Za-z0-9_.$-])memory\s*\(([^)]*)\)', _text):
            _body = _mm.group(1)
            if (re.search(
                    r'(?<![A-Za-z0-9_.$-])(?:none|read)'
                    r'(?![A-Za-z0-9_.$-])', _body)
                    and not re.search(
                        r'(?<![A-Za-z0-9_.$-])write'
                        r'(?![A-Za-z0-9_.$-])', _body)):
                return True
        return False

    def _attrs_text_with_groups(_suffix):
        _txt = _suffix or ""
        for _g in re.findall(r'#(\d+)\b', _suffix or ""):
            _txt += " " + _attr_groups.get(_g, "")
        return _txt

    _safe_decl_attrs = set()
    for _line in lines:
        _s = strip_comment_and_mask_strings(_line).strip()
        if not _s.startswith(("declare ", "define ")):
            continue
        _cm = CALLEE_RE.search(_s)
        if not _cm:
            continue
        _callee = _cm.group(1).strip('"')
        _open = _cm.end() - 1
        _close = find_matching(_s, _open)
        _suffix = _s[_close + 1:] if _close >= 0 else ""
        if _attrs_are_nonwriting(_attrs_text_with_groups(_suffix)):
            _safe_decl_attrs.add(_callee)

    _call_kw_re = re.compile(r'\b(?:call|invoke)\b')

    def _call_is_nonwriting(_raw_line):
        _s = strip_comment_and_mask_strings(_raw_line)
        if not _call_kw_re.search(_s):
            return True
        _cm = CALLEE_RE.search(_s)
        if not _cm:
            return False
        _callee = _cm.group(1).strip('"')
        if _callee == "free" or _callee.startswith(
                ("llvm.dbg.", "llvm.lifetime.")):
            return True
        _open = _cm.end() - 1
        _close = find_matching(_s, _open)
        if _close < 0:
            return False
        _suffix = _s[_close + 1:]
        if _attrs_are_nonwriting(_attrs_text_with_groups(_suffix)):
            return True
        return _callee in _safe_decl_attrs

    def _qualify_slot_store_lift(slot_tok, load_indices):
        if slot_tok in _slot_qualified:
            return _slot_qualified[slot_tok]
        _slot_qualified[slot_tok] = False
        is_global = slot_tok.startswith("@")
        # Positive proof that the loaded slot is a pointer object:
        # globals must be explicitly declared ``global ptr`` (reject
        # ``global i64`` and undeclared symbols).  Non-global slots are
        # either trusted GT/external pointer expressions (no local
        # store needed) or local alloca/spill slots that must have at
        # least one provable pointer store below (reject no-store
        # slots / untrusted pointer parameters / aliases of unknown
        # origin).
        if is_global and not _global_declared_ptr(slot_tok):
            return False
        is_trusted = _is_trusted_ptr_slot(slot_tok)
        ptr_aliases, int_aliases = _alias_closure(slot_tok)
        alias_alt = "|".join(
            re.escape(_t) for _t in sorted(ptr_aliases, key=len, reverse=True))
        alias_pat = re.compile(
            r'(?<![A-Za-z0-9_.$-])(?:' + alias_alt
            + r')(?![A-Za-z0-9_.$-])')
        alias_atom = r'(?:' + "|".join(
            re.escape(_t) for _t in sorted(ptr_aliases, key=len, reverse=True)
        ) + r')(?![A-Za-z0-9_.$-])'
        call_alt = "|".join(
            re.escape(_t)
            for _t in sorted(ptr_aliases | int_aliases, key=len, reverse=True))
        call_pat = re.compile(
            r'(?<![A-Za-z0-9_.$-])(?:' + call_alt
            + r')(?![A-Za-z0-9_.$-])')
        # A direct alias address or the ``inttoptr(ptrtoint(alias))``
        # round-trip emitted when a symbolized global/alias address feeds
        # a store target (canonicalized before opt folds it back).
        addr_expr = (
            r'(?:' + alias_atom
            + r'|inttoptr\s*\(\s*i64\s+ptrtoint\s*\(\s*ptr\s+'
            + alias_atom
            + r'\s+to\s+i64\s*\)\s+to\s+ptr\s*\))')
        roundtrip_addr_re = re.compile(
            r'^inttoptr\s*\(\s*i64\s+ptrtoint\s*\(\s*ptr\s+('
            + _ptr_tok_group + r')\s+to\s+i64\s*\)\s+to\s+ptr\s*\)$')

        def _store_target(_addr):
            _addr = _addr.strip()
            _m = roundtrip_addr_re.match(_addr)
            return _m.group(1) if _m else _addr

        rewrites = []
        provable_stores = 0
        unsafe_non_alias_calls = []
        ok = True
        for _li in range(def_start + 1, def_end):
            _line = strip_comment(lines[_li])
            if not alias_pat.search(_line):
                # A call may receive an integer ptrtoint intermediate
                # (derived from the slot) and reconstruct a pointer in
                # the callee; constrain it by the same CFG reachability.
                if (call_pat.search(_line)
                        and re.search(r'\b(?:call|invoke)\b', _line)):
                    if (not is_trusted
                            or _call_reaches_any_load(_li, load_indices)):
                        ok = False
                        break
                elif (_call_kw_re.search(
                        strip_comment_and_mask_strings(lines[_li]))
                        and not _call_is_nonwriting(lines[_li])
                        and _call_reaches_any_load(_li, load_indices)):
                    unsafe_non_alias_calls.append(_li)
                continue
            _dm = DEF_RE.match(_line)
            if _dm and (_dm.group(2) in ptr_aliases
                        or _dm.group(2) in int_aliases):
                # The slot / alias definition itself (or a ptrtoint
                # intermediate) is a value derivation, never a write.
                continue
            _sm = re.match(
                r'^(\s*)store\s+i64\s+(%[^\s,]+)\s*,\s*ptr\s+'
                + '(' + addr_expr + r')(.*)$', _line)
            if _sm and _sm.group(2) in _ptrtoint_src:
                rewrites.append(
                    (_li, f"{_sm.group(1)}store ptr {_ptrtoint_src[_sm.group(2)]}, "
                          f"ptr {_store_target(_sm.group(3))}{_sm.group(4)}"))
                provable_stores += 1
                continue
            _smc = re.match(
                r'^(\s*)store\s+i64\s+ptrtoint\s*\(\s*ptr\s+'
                r'((?:%|@)(?:"[^"]+"|[A-Za-z0-9_.$-]+)|null)\s+to\s+i64\s*\)'
                r'\s*,\s*ptr\s+'
                + '(' + addr_expr + r')(.*)$', _line)
            if _smc:
                rewrites.append(
                    (_li, f"{_smc.group(1)}store ptr {_smc.group(2)}, "
                          f"ptr {_store_target(_smc.group(3))}{_smc.group(4)}"))
                provable_stores += 1
                continue
            # Already pointer-typed stores are safe as-is.
            _sp = re.match(
                r'^\s*store\s+ptr\s+.+?,\s*ptr\s+'
                + addr_expr + r'(?:\s|,|$)', _line)
            if _sp:
                provable_stores += 1
                continue
            _lm = re.match(
                r'^\s*(?:%[^\s=]+\s*=\s*)?load\s+(?:i64|ptr)\s*,\s*ptr\s+'
                + addr_expr, _line)
            if _lm:
                continue
            # Any call/invoke referencing the slot or one of its aliases
            # is allowed only when it cannot reach any lifted load in
            # the real CFG (a loop backedge or a branch-ordered block
            # can reach a load that is textually earlier).
            if (re.search(r'\b(?:call|invoke)\b', _line)
                    and call_pat.search(_line)):
                if (not is_trusted
                        or _call_reaches_any_load(_li, load_indices)):
                    ok = False
                    break
                continue
            # Read-only pointer/value uses never mutate the slot.
            if re.match(
                    r'^\s*' + SSA_TOKEN_RE
                    + r'\s*=\s*(?:ptrtoint|icmp|freeze)\b', _line):
                continue
            if re.match(
                    r'^\s*' + SSA_TOKEN_RE
                    + r'\s*=\s*(?:getelementptr|bitcast|addrspacecast|'
                    r'phi|select)\b', _line):
                continue
            if re.match(r'^\s*ret\b', _line):
                continue
            ok = False
            break
        if (ok and is_trusted and provable_stores == 0
                and unsafe_non_alias_calls):
            ok = False
        if ok and (is_global or is_trusted or provable_stores > 0):
            _slot_qualified[slot_tok] = True
            for _li, _new in rewrites:
                _store_rewrites[_li] = _new
            if rewrites:
                stats["fix3_store_lifted"] += len(rewrites)
            return True
        return False

    # Collect load-lift candidates first so a slot's use check can
    # require every potentially mutating call to be CFG-unreachable
    # from every lifted load of that slot.
    _load_candidates = []
    _slot_load_indices = collections.defaultdict(list)
    for _idx, (_ind, _res, _rhs) in list(defs.items()):
        if not re.match(r'^load\s+i64\b', _rhs):
            continue
        _u = _uses.get(_res, [])
        if not _u or _res not in _reaches:
            continue
        if any(k not in ("inttoptr", "select", "phi", "addsub", "icmp")
               for k in _u):
            continue
        # Fail-safe: only insert a parallel ``load ptr`` after proving every
        # store to the loaded slot is (or can be rewritten to) a typed
        # ``store ptr``.  Otherwise a ``store i64`` + ``load ptr`` pair
        # would read a pointer with no provenance (Alive2 UB); keep the
        # original i64 load + inttoptr chain untouched instead.
        _lm2 = re.match(
            r'^load\s+i64\s*,\s*ptr\s+(%[^\s,]+|@[^\s,]+)', _rhs.strip())
        if not _lm2:
            continue
        _slot = _lm2.group(1)
        _load_candidates.append((_idx, _ind, _res, _rhs, _slot))
        _slot_load_indices[_slot].append(_idx)
    for _idx, _ind, _res, _rhs, _slot in _load_candidates:
        if not _qualify_slot_store_lift(_slot, _slot_load_indices[_slot]):
            continue
        _new_rhs = re.sub(r'^load\s+i64\b', 'load ptr', _rhs, count=1)
        _fresh = fresh_name(_res)
        inserts_before[_idx].append(f"{_ind}{_fresh} = {_new_rhs}")
        ptr_of[_res] = _fresh
        stats["fix3_load_lifted"] += 1

    icmp_rewrites = {}  # line idx -> new rhs
    subst = {}  # inttoptr result -> ptr token

    def _tok_is_ptr_tainted(tok, tainted):
        """True when an i64 token may carry pointer bits (ptrtoint-derived)."""
        t = (tok or "").strip()
        if t in ("0", "null", "zeroinitializer", "true", "false"):
            return False
        if t in tainted:
            return True
        if re.search(r'\bptrtoint\b', t):
            return True
        return False

    def _compute_ptr_taint():
        """Fixed point: SSA tokens whose i64 value may be pointer-derived.

        Used as a soundness guard: an unresolved pointer-tainted operand
        (e.g. a loop phi seeded by a ptrtoint) must never be treated as a
        proven integer offset, or ``add i64 %p, %w2`` (two pointers added
        as integers) would be mis-lifted to a GEP.

        Taint propagates conservatively through every non-icmp/fcmp
        instruction: bitwise/arithmetic/shift/cast/freeze/select/phi/add/sub
        and integer-returning calls all inherit taint from any tainted i64
        operand.  Pointer-typed results (e.g. ``inttoptr``) are not i64
        values and are skipped, so passing a recovered pointer to a call
        does not taint the call's integer return value.
        """
        # SSA values whose result is ptr-typed (never i64 bit carriers).
        ptr_typed = set()
        if header:
            for ptype, pname in header["params"]:
                if ptype == "ptr" and pname:
                    ptr_typed.add(pname)
        for _i, res, rhs in defs.values():
            if (res in ptr_typed
                    or INTOPT_RE.match(rhs)
                    or rhs.startswith(("alloca", "getelementptr",
                                       "addrspacecast"))
                    or re.match(r'^load\s+(?:(?:volatile|atomic)\s+)*ptr\b', rhs)
                    or re.match(r'^select\s+(?:\S+\s+)*i1\s+\S+,\s*ptr\b', rhs)
                    or re.match(r'^phi\s+ptr\b', rhs)):
                ptr_typed.add(res)
                continue
            if "call " in rhs or rhs.startswith(("tail call", "call")):
                cm = CALLEE_RE.search(rhs)
                if cm:
                    toks = cp.split_ws_top(rhs[:cm.start()])
                    type_toks = [t for t in toks
                                 if t not in ("tail", "musttail", "notail",
                                              "call")
                                 and not t.startswith("%")]
                    if type_toks and type_toks[-1] == "ptr":
                        ptr_typed.add(res)
        # Seed with pointer-derived i64 values already recovered (e.g. a
        # lifted ``load i64`` that is really a pointer load).
        tainted = {k for k in ptr_of if k not in ptr_typed}
        changed = True
        while changed:
            changed = False
            for _i, res, rhs in defs.values():
                if res in tainted or res in ptr_typed:
                    continue
                if re.match(r'^ptrtoint\s+.*?\bto\s+i\d+\b', rhs):
                    tainted.add(res)
                    changed = True
                    continue
                if re.match(r'^(?:icmp|fcmp)\b', rhs):
                    continue
                toks = [mm.group(0) for mm in re.finditer(SSA_RE, rhs)]
                if (any(t in tainted for t in toks)
                        or re.search(r'\bptrtoint\s*\(', rhs)):
                    tainted.add(res)
                    changed = True
        return tainted

    ptr_tainted = _compute_ptr_taint()

    def _addsub_ptr(tok, mapping):
        """Pointer token for an add/sub operand, or None.

        Literal 0/null and ptrtoint-of-null are integer offsets, not
        pointer bases: treating them as ``null`` would misread
        ``sub i64 0, %x`` as pointer arithmetic.
        """
        t = (tok or "").strip()
        if t in ("0", "null", "zeroinitializer"):
            return None
        p = _operand_ptr(t, mapping)
        if p is None or p == "null":
            return None
        return p

    def _run_fixpoint():
        for _round in range(24):
            changed = False
            for idx in sorted(defs):
                indent, result, rhs = defs[idx]
                # ptrtoint seed
                m = PTRTOINT_RE.match(rhs)
                if m and result not in ptr_of:
                    inner = m.group(1).strip()
                    tok = inner if (inner.startswith("%") or inner.startswith("@")
                                    or inner == "null") else None
                    if tok:
                        ptr_of[result] = tok
                        stats["fix3_ptrtoint_seeds"] += 1
                        changed = True
                    continue
                # inttoptr elimination candidate
                m = INTOPT_RE.match(rhs)
                if m:
                    tok = _operand_ptr(m.group(1), ptr_of)
                    if tok and result not in subst:
                        subst[result] = tok
                        stats["fix3_inttoptr_eliminated"] += 1
                        changed = True
                    continue
                # select i64 of known pointers
                sel = _parse_select_i64(rhs)
                if sel and result not in ptr_of:
                    cond, a, b = sel
                    pa, pb = _operand_ptr(a, ptr_of), _operand_ptr(b, ptr_of)
                    if pa and pb:
                        fresh = fresh_name(result)
                        inserts_before[idx].append(
                            f"{indent}{fresh} = select i1 {cond}, ptr {pa}, ptr {pb}")
                        ptr_of[result] = fresh
                        stats["fix3_select_lifted"] += 1
                        changed = True
                    continue
                # phi i64 of known pointers
                ph = _parse_phi_i64(rhs)
                if ph and result not in ptr_of:
                    toks = [_operand_ptr(v, ptr_of) for (v, _l) in ph]
                    if all(toks):
                        fresh = fresh_name(result)
                        incoming = ", ".join(f"[ {t}, {l} ]" for t, (_v, l) in zip(toks, ph))
                        inserts_before[idx].append(f"{indent}{fresh} = phi ptr {incoming}")
                        ptr_of[result] = fresh
                        stats["fix3_phi_lifted"] += 1
                        changed = True
                    continue
                # add/sub pointer arithmetic
                ad = _parse_addsub_i64(rhs)
                if ad and result not in ptr_of:
                    op, a, b = ad
                    pa, pb = _addsub_ptr(a, ptr_of), _addsub_ptr(b, ptr_of)
                    if bool(pa) != bool(pb):
                        base = pa or pb
                        off = b if pa else a
                        # An unresolved pointer-derived operand is not a
                        # proven integer offset (e.g. ptr + ptr).
                        if _tok_is_ptr_tainted(off, ptr_tainted):
                            continue
                        if op == "sub" and pb:
                            pass  # int - ptr is not a pointer; skip
                        else:
                            fresh = fresh_name(result)
                            new_lines = []
                            if op == "add":
                                index_tok = off.strip()
                            else:
                                cval = parse_int_literal(off.strip())
                                if cval is not None and -(1 << 63) <= -cval <= (1 << 63) - 1:
                                    index_tok = str(-cval)
                                else:
                                    neg = fresh_name(result)
                                    # binary-op second operands are untyped
                                    # in textual IR (`sub i64 0, %x`).
                                    new_lines.append(
                                        f"{indent}{neg} = sub i64 0, {off.strip()}")
                                    index_tok = neg
                            new_lines.append(
                                f"{indent}{fresh} = getelementptr i8, ptr {base}, i64 {index_tok}")
                            inserts_before[idx].extend(new_lines)
                            ptr_of[result] = fresh
                            stats["fix3_gep_lifted"] += 1
                            changed = True
                    continue
                # icmp eq/ne on known pointers
                ic = _parse_icmp_i64(rhs)
                if ic and idx not in icmp_rewrites:
                    pred, a, b = ic
                    pa, pb = _operand_ptr(a, ptr_of), _operand_ptr(b, ptr_of)
                    if pa and pb:
                        # icmp's second operand is untyped in textual IR:
                        # `icmp eq ptr %p, null`, not `..., ptr null`.
                        icmp_rewrites[idx] = f"icmp {pred} ptr {pa}, {pb}"
                        stats["fix3_icmp_lifted"] += 1
                        changed = True
            if not changed:
                break

    _run_fixpoint()

    # --- loop-carried pointer SCC lifting ------------------------------
    # The fixpoint above needs every phi incoming edge and every add/sub
    # base to already be resolved, so a loop-carried pointer recurrence
    # such as
    #   %p = phi i64 [ %w, %entry ], [ %p.next, %latch ]
    #   %p.next = add i64 %p, %n
    # deadlocks (phi waits for add, add waits for phi).  Lift one whole
    # strongly-connected component at once only when every node is
    # provably a pointer recurrence seeded by an already-known pointer.
    def _lift_pointer_sccs():
        cand = {}
        for idx in sorted(defs):
            _ind, result, rhs = defs[idx]
            if result in ptr_of or result in subst:
                continue
            ph = _parse_phi_i64(rhs)
            if ph:
                cand[result] = (idx, "phi", ph)
                continue
            sel = _parse_select_i64(rhs)
            if sel:
                cand[result] = (idx, "select", sel)
                continue
            ad = _parse_addsub_i64(rhs)
            if ad:
                cand[result] = (idx, "addsub", ad)
        if not cand:
            return 0

        def _operands_of(kind, parsed):
            if kind == "phi":
                return [v.strip() for (v, _l) in parsed]
            if kind == "select":
                return [parsed[1].strip(), parsed[2].strip()]
            return [parsed[1].strip(), parsed[2].strip()]

        def _cand_is_ptr_derived(start):
            """True when candidate ``start`` carries pointer provenance.

            Reject any candidate that is itself ptr-tainted / already a
            resolved pointer, or that reaches such a value (or a ptrtoint
            constant expression) through its candidate dependency chain.
            A pure-integer phi/select/add/sub candidate reaches no
            pointer seed and is therefore safe as a GEP integer offset.
            """
            seen = set()
            stack = [(start or "").strip()]
            while stack:
                tok = stack.pop()
                if not tok or tok in seen:
                    continue
                seen.add(tok)
                if tok in ptr_of or _tok_is_ptr_tainted(tok, ptr_tainted):
                    return True
                entry = cand.get(tok)
                if entry is not None:
                    _idx2, kind2, parsed2 = entry
                    stack.extend(_operands_of(kind2, parsed2))
            return False

        adj = collections.defaultdict(set)
        radj = collections.defaultdict(set)
        for u, (_idx, kind, parsed) in cand.items():
            for tok in _operands_of(kind, parsed):
                if tok in cand:
                    adj[u].add(tok)
                    radj[tok].add(u)

        # Iterative Kosaraju SCC decomposition over the candidate graph.
        visited = set()
        order = []
        for v in sorted(cand):
            if v in visited:
                continue
            visited.add(v)
            stack = [(v, iter(sorted(adj.get(v, ()))))]
            while stack:
                node, it = stack[-1]
                try:
                    w = next(it)
                except StopIteration:
                    order.append(node)
                    stack.pop()
                    continue
                if w not in visited:
                    visited.add(w)
                    stack.append((w, iter(sorted(adj.get(w, ())))))
        visited2 = set()
        comps = []
        for v in reversed(order):
            if v in visited2:
                continue
            comp = []
            st = [v]
            visited2.add(v)
            while st:
                x = st.pop()
                comp.append(x)
                for w in radj.get(x, ()):
                    if w not in visited2:
                        visited2.add(w)
                        st.append(w)
            comps.append(comp)

        lifted_sccs = 0
        for comp in comps:
            # Only genuinely cyclic SCCs (multi-node cycle or self-loop)
            # qualify; a singleton without a self-edge would have been
            # handled by the plain fixpoint.
            if len(comp) == 1 and comp[0] not in adj.get(comp[0], ()):
                continue
            if not any(cand[x][1] == "phi" for x in comp):
                continue
            in_comp = set(comp)
            plans = {}
            seed = False
            valid = True
            for x in comp:
                idx, kind, parsed = cand[x]
                if kind == "phi":
                    inc = []
                    for v, label in parsed:
                        vt = v.strip()
                        if vt in in_comp:
                            inc.append((vt, label))
                            continue
                        p = _operand_ptr(vt, ptr_of)
                        if p is None:
                            valid = False
                            break
                        if p != "null":
                            seed = True
                        inc.append((vt, label))
                    if not valid:
                        break
                    plans[x] = ("phi", inc)
                elif kind == "select":
                    cond, a, b = parsed
                    at, bt = a.strip(), b.strip()
                    for vt in (at, bt):
                        if vt in in_comp:
                            continue
                        p = _operand_ptr(vt, ptr_of)
                        if p is None:
                            valid = False
                            break
                        if p != "null":
                            seed = True
                    if not valid:
                        break
                    plans[x] = ("select", cond.strip(), at, bt)
                else:  # addsub
                    op, a, b = parsed
                    at, bt = a.strip(), b.strip()
                    pa = (at in in_comp) or (_addsub_ptr(at, ptr_of) is not None)
                    pb = (bt in in_comp) or (_addsub_ptr(bt, ptr_of) is not None)
                    if op == "sub":
                        if not (pa and not pb):
                            valid = False
                            break
                        base_tok, off_tok = at, bt
                    else:
                        if pa == pb:
                            valid = False
                            break
                        base_tok, off_tok = (at, bt) if pa else (bt, at)
                    # An unresolved candidate offset is usable only when
                    # it is provably pure integer: never a ptr-tainted
                    # value, resolved pointer, or candidate reachable from
                    # an external pointer seed (e.g. another pointer SCC).
                    if off_tok in cand and _cand_is_ptr_derived(off_tok):
                        valid = False
                        break
                    if _tok_is_ptr_tainted(off_tok, ptr_tainted):
                        valid = False
                        break
                    for vt in (at, bt):
                        if vt in in_comp:
                            continue
                        p = _operand_ptr(vt, ptr_of)
                        if p is not None and p != "null":
                            seed = True
                    plans[x] = ("gep", op, base_tok, off_tok)
            if not valid or not seed:
                continue

            ordered = sorted(comp, key=lambda r: cand[r][0])
            fresh = {r: fresh_name(r) for r in ordered}

            def _ptr_tok(tok):
                t = tok.strip()
                if t in fresh:
                    return fresh[t]
                p = _operand_ptr(t, ptr_of)
                return p if p is not None else t

            for x in ordered:
                idx, kind, _parsed = cand[x]
                indent, _res, _rhs = defs[idx]
                plan = plans[x]
                if kind == "phi":
                    incoming = ", ".join(
                        f"[ {_ptr_tok(vt)}, {label} ]" for vt, label in plan[1])
                    inserts_before[idx].append(
                        f"{indent}{fresh[x]} = phi ptr {incoming}")
                    stats["fix3_phi_lifted"] += 1
                elif kind == "select":
                    _tag, cond, at, bt = plan
                    inserts_before[idx].append(
                        f"{indent}{fresh[x]} = select i1 {cond}, "
                        f"ptr {_ptr_tok(at)}, ptr {_ptr_tok(bt)}")
                    stats["fix3_select_lifted"] += 1
                else:
                    _tag, op, base_tok, off_tok = plan
                    base_ptr = _ptr_tok(base_tok)
                    new_lines = []
                    if op == "add":
                        index_tok = off_tok
                    else:
                        cval = parse_int_literal(off_tok)
                        if cval is not None and -(1 << 63) <= -cval <= (1 << 63) - 1:
                            index_tok = str(-cval)
                        else:
                            neg = fresh_name(x)
                            new_lines.append(
                                f"{indent}{neg} = sub i64 0, {off_tok}")
                            index_tok = neg
                    new_lines.append(
                        f"{indent}{fresh[x]} = getelementptr i8, "
                        f"ptr {base_ptr}, i64 {index_tok}")
                    inserts_before[idx].extend(new_lines)
                    stats["fix3_gep_lifted"] += 1
            for r in ordered:
                ptr_of[r] = fresh[r]
            stats["fix3_scc_lifted"] += 1
            stats["fix3_scc_nodes"] += len(ordered)
            lifted_sccs += 1
        return lifted_sccs

    for _scc_round in range(max(1, len(defs))):
        if not _lift_pointer_sccs():
            break
        _run_fixpoint()

    if not inserts_before and not icmp_rewrites and not subst and not _store_rewrites:
        return li_text, dict(stats)

    new_lines = []
    for i, line in enumerate(lines):
        if i in inserts_before:
            new_lines.extend(inserts_before[i])
        if i in icmp_rewrites and i in defs:
            indent, result, _rhs = defs[i]
            new_lines.append(f"{indent}{result} = {icmp_rewrites[i]}")
        elif i in _store_rewrites:
            new_lines.append(_store_rewrites[i])
        else:
            new_lines.append(line)
    # substitute eliminated inttoptr results (everywhere except their def)
    def_line_of = {result: idx for idx, (_i, result, _r) in defs.items()}
    for res, tok in subst.items():
        pat = re.compile(re.escape(res) + r"(?![" + NAME_CHARS + r"])")
        own = def_line_of.get(res)
        # line indices shifted by inserts; recompute own line position by
        # scanning new_lines for the definition prefix.
        for j, ln in enumerate(new_lines):
            mj = DEF_RE.match(strip_comment(ln))
            if mj and mj.group(2) == res:
                continue
            if pat.search(ln):
                new_lines[j] = pat.sub(tok, ln)
    stats["inttoptr_after_textual"] = "\n".join(new_lines).count("inttoptr")
    return "\n".join(new_lines) + "\n", dict(stats)


# Shim for the ``vb.<name>`` references in the v2c section.
vb = types.SimpleNamespace(
    CALLEE_RE=CALLEE_RE, NAME_CHARS=NAME_CHARS, SSA_RE=SSA_RE,
    _parse_phi_i64=_parse_phi_i64, _parse_select_i64=_parse_select_i64,
    find_call_sites=find_call_sites, header_map=header_map,
    int_bits=int_bits, is_int_type=is_int_type,
    parse_call_site=parse_call_site, parse_int_literal=parse_int_literal,
    parse_typed_operand=parse_typed_operand, strip_comment=strip_comment,
    wrap_int_text=wrap_int_text,
)



# --- v2c stage: llvm.mem* intrinsic alignment ----------------------

FAMILIES = {
    "memset": ("llvm.memset.p0.i64", "ptr, i8, i64, i1"),
    "memcpy": ("llvm.memcpy.p0.p0.i64", "ptr, ptr, i64, i1"),
    "memmove": ("llvm.memmove.p0.p0.i64", "ptr, ptr, i64, i1"),
}

INTR_TO_FAMILY = {v[0]: k for k, v in FAMILIES.items()}

INT_LITERAL_RE = re.compile(r'^-?(0[xX][0-9a-fA-F]+|\d+)$')

def word_pat(tok):
    return re.compile(re.escape(tok) + r"(?![" + vb.NAME_CHARS + r"])")

class PtrTracer:
    """Rebuild ptr-typed tokens for i64 values that provably carry a
    pointer, inserting reconstruction instructions before the defining
    line of the i64 value (which dominates every use, hence the mem
    call).  Insertions are collected as {line_idx: [text]}; the caller
    must merge them with call-site insertions at assembly.
    """

    def __init__(self, lines):
        self.lines = lines
        self.defs = {}          # ssa -> (line_idx, indent, rhs)
        self.all_ssa = set()
        self.declares, _defines = vb.header_map("\n".join(lines) + "\n")
        for i, line in enumerate(lines):
            core = vb.strip_comment(line)
            m = DEF_RE.match(core)
            if m:
                self.defs[m.group(2)] = (i, m.group(1), m.group(3).strip())
                self.all_ssa.add(m.group(2))
            for mm in re.finditer(vb.SSA_RE, core):
                self.all_ssa.add(mm.group(0))
        # ptr-typed SSA values that are their own ptr token
        self.ptr_known = {}
        define_idx, header = self._define_header()
        if header:
            for ptype, pname in header["params"]:
                if ptype == "ptr" and pname:
                    self.ptr_known[pname] = pname
        for ssa, (_idx, _ind, rhs) in self.defs.items():
            if rhs.startswith(("alloca", "getelementptr", "addrspacecast")):
                self.ptr_known[ssa] = ssa
            elif re.match(r'^load\s+ptr\b', rhs):
                self.ptr_known[ssa] = ssa
            elif re.match(r'^inttoptr\b', rhs):
                self.ptr_known[ssa] = ssa
            elif re.match(r'^select\s+(?:\S+\s+)*i1\s+\S+,\s*ptr\b', rhs):
                self.ptr_known[ssa] = ssa
            elif re.match(r'^phi\s+ptr\b', rhs):
                self.ptr_known[ssa] = ssa
            elif "call " in rhs or rhs.startswith(("tail call", "musttail call")):
                cm = vb.CALLEE_RE.search(rhs)
                tok = None
                if cm:
                    callee = cm.group(1).strip('"')
                    h = self.declares.get(callee)
                    if h is not None and h["ret"] == "ptr":
                        tok = ssa
                    else:
                        type_toks = [t for t in cp.split_ws_top(rhs[:cm.start()])
                                     if t not in ("tail", "musttail", "notail", "call")
                                     and not t.startswith("%")]
                        if type_toks and type_toks[-1] == "ptr":
                            tok = ssa
                if tok:
                    self.ptr_known[tok] = tok
        self.inserts_before = collections.defaultdict(list)
        self.memo = {}
        self.in_progress = set()
        self.ctr = 0
        self.stats = collections.Counter()

    def _define_header(self):
        for i, line in enumerate(self.lines):
            if line.strip().startswith("define "):
                return i, cv2.parse_header(line)
        return -1, None

    def fresh(self, base):
        while True:
            self.ctr += 1
            cand = f"%_v2cptr{self.ctr}"
            if cand not in self.all_ssa:
                self.all_ssa.add(cand)
                return cand

    def _ptr_operand_token(self, tok):
        """Ptr token for a ptr-typed operand token (SSA/@global/null/const-expr)."""
        t = (tok or "").strip()
        if t in ("null", "zeroinitializer"):
            return "null"
        if t.startswith("@"):
            return t
        if t.startswith("%"):
            # a ptrtoint operand is ptr-typed by construction in valid IR
            return self.ptr_known.get(t, t)
        return None

    def resolve_val(self, val):
        """Ptr token for an i64 value token, or None when untraceable."""
        t = (val or "").strip()
        m = PTRTOINT_CONST_RE.match(t)
        if m:
            return self._ptr_operand_token(m.group(1))
        if not t.startswith("%"):
            return None
        if t in self.memo:
            return self.memo[t]
        if t in self.in_progress:
            return None
        if t in self.ptr_known and t not in self.defs:
            return self.ptr_known[t]
        entry = self.defs.get(t)
        if entry is None:
            self.memo[t] = None
            return None
        self.in_progress.add(t)
        try:
            result = self._resolve_def(t, entry)
        finally:
            self.in_progress.discard(t)
        self.memo[t] = result
        return result

    def _binary_i64(self, rhs, op):
        m = re.match(r'^' + op + r'(?:\s+(?:nuw|nsw|exact|disjoint|nneg))*\s+'
                     r'i64\s+(.+?),\s*(.+)$', rhs)
        return m.groups() if m else None

    def _resolve_def(self, ssa, entry):
        idx, indent, rhs = entry
        # ptrtoint seed
        m = PTRTOINT_RE.match(rhs)
        if m:
            tok = self._ptr_operand_token(m.group(1))
            if tok:
                self.stats["ptr_direct_ptrtoint"] += 1
            return tok
        # add / sub pointer arithmetic
        for op in ("add", "sub"):
            ab = self._binary_i64(rhs, op)
            if not ab:
                continue
            a, b = ab[0].strip(), ab[1].strip()
            pa, pb = self.resolve_val(a), self.resolve_val(b)
            if op == "add":
                if bool(pa) == bool(pb):
                    return None
                base, off = (pa, b) if pa else (pb, a)
                index_tok = off
            else:
                if pb or not pa:
                    return None
                base = pa
                cval = vb.parse_int_literal(b)
                if cval is not None:
                    index_tok = str(-cval)
                else:
                    neg = self.fresh(ssa)
                    self.inserts_before[idx].append(
                        f"{indent}{neg} = sub i64 0, {b}")
                    index_tok = neg
            fresh = self.fresh(ssa)
            self.inserts_before[idx].append(
                f"{indent}{fresh} = getelementptr i8, ptr {base}, i64 {index_tok}")
            self.stats["ptr_direct_gep"] += 1
            return fresh
        # select i64 of known pointers
        sel = vb._parse_select_i64(rhs)
        if sel:
            cond, a, b = sel
            pa, pb = self.resolve_val(a.strip()), self.resolve_val(b.strip())
            if pa and pb:
                fresh = self.fresh(ssa)
                self.inserts_before[idx].append(
                    f"{indent}{fresh} = select i1 {cond}, ptr {pa}, ptr {pb}")
                self.stats["ptr_direct_select"] += 1
                return fresh
            return None
        # phi i64 of known pointers
        ph = vb._parse_phi_i64(rhs)
        if ph:
            toks = [self.resolve_val(v) for (v, _l) in ph]
            if all(toks):
                fresh = self.fresh(ssa)
                incoming = ", ".join(f"[ {tk}, {l} ]" for tk, (_v, l) in zip(toks, ph))
                self.inserts_before[idx].append(
                    f"{indent}{fresh} = phi ptr {incoming}")
                self.stats["ptr_direct_phi"] += 1
                return fresh
            return None
        # load i64 of a known pointer address -> parallel load ptr
        if re.match(r'^load\s+i64\b', rhs):
            new_rhs = re.sub(r'^load\s+i64\b', 'load ptr', rhs, count=1)
            addr = self._load_address(new_rhs)
            if addr is not None:
                fresh = self.fresh(ssa)
                self.inserts_before[idx].append(f"{indent}{fresh} = {new_rhs}")
                self.stats["ptr_direct_load"] += 1
                return fresh
            return None
        return None

    def _load_address(self, rhs):
        """Address token of a `load ptr, ptr ADDR...` rhs, or None."""
        m = re.match(r'^load\s+ptr\s*,\s*ptr\s+(.+?)(?:\s*,\s*|\s*$)', rhs)
        if not m:
            return None
        addr = m.group(1).strip()
        if addr.startswith("%"):
            return addr if addr in self.ptr_known else None
        if addr.startswith("@") or addr == "null":
            return addr
        return None

def _adapt_int_arg(arg_type, arg_val, target_bits, inserts, indent, ctr, all_ssa):
    """Adapt an integer argument to ``target_bits``.  Returns arg text
    ``iN <tok>``; temporaries go to ``inserts`` (before the call)."""
    val = (arg_val or "").strip()
    if INT_LITERAL_RE.match(val):
        n = vb.parse_int_literal(val)
        return f"i{target_bits} {vb.wrap_int_text(n, target_bits)}"
    bits = vb.int_bits(arg_type)
    if bits == target_bits:
        return f"i{target_bits} {val}"
    if bits is not None and bits > target_bits:
        op = "trunc"
    elif bits is not None and bits < target_bits:
        op = "zext"
    else:
        op = "trunc"
    while True:
        ctr[0] += 1
        tmp = f"%_v2cval{ctr[0]}"
        if tmp not in all_ssa:
            all_ssa.add(tmp)
            break
    inserts.append(f"{indent}{tmp} = {op} {arg_type} {val} to i{target_bits}")
    return f"i{target_bits} {tmp}"

def convert_side(text, families):
    """Rewrite libc calls of ``families`` to llvm.mem* intrinsics.

    Returns (new_text, stats_dict).  ``families`` is a set of libc names
    ('memset'/'memcpy'/'memmove') to convert on this side.
    """
    stats = collections.Counter()
    lines = text.splitlines()
    tracer = PtrTracer(lines)
    ctr = [0]
    inserts_before_call = collections.defaultdict(list)
    inserts_after_call = collections.defaultdict(list)
    replacements = {}   # line idx -> new line text
    subst = {}          # old result ssa -> replacement ptr token
    subst_def_lines = set()

    def fresh_tmp(prefix):
        while True:
            ctr[0] += 1
            cand = f"%_v2c{prefix}{ctr[0]}"
            if cand not in tracer.all_ssa:
                tracer.all_ssa.add(cand)
                return cand

    def ptr_token_for(arg_text, line_idx, indent):
        atype, aval = vb.parse_typed_operand(arg_text)
        if atype is None:
            return None
        aval = (aval or "").strip()
        if atype == "ptr":
            return aval
        if aval in ("null", "zeroinitializer"):
            return "null"
        m = PTRTOINT_CONST_RE.match(aval)
        if m:
            tok = tracer._ptr_operand_token(m.group(1))
            if tok:
                stats["ptr_direct_constexpr"] += 1
                return tok
        if INT_LITERAL_RE.match(aval):
            n = vb.parse_int_literal(aval)
            if n == 0:
                return "null"
            tmp = fresh_tmp("ptr")
            inserts_before_call[line_idx].append(
                f"{indent}{tmp} = inttoptr i64 {vb.wrap_int_text(n, 64)} to ptr")
            stats["ptr_inttoptr_fallback"] += 1
            return tmp
        tok = tracer.resolve_val(aval)
        if tok:
            return tok
        tmp = fresh_tmp("ptr")
        inserts_before_call[line_idx].append(
            f"{indent}{tmp} = inttoptr {atype} {aval} to ptr")
        stats["ptr_inttoptr_fallback"] += 1
        tracer.all_ssa.add(tmp)
        return tmp

    for idx, line in enumerate(lines):
        core = vb.strip_comment(line)
        site = vb.parse_call_site(core)
        if site is None or site["name"] not in families:
            continue
        fam = site["name"]
        intr_name, _decl_params = FAMILIES[fam]
        if site["kw"] != "call":
            stats[f"skipped_invoke_{fam}"] += 1
            continue
        if len(site["args"]) != 3:
            stats[f"skipped_arity_{fam}"] += 1
            continue
        indent = site["indent"]
        dst = ptr_token_for(site["args"][0], idx, indent)
        if dst is None:
            stats[f"skipped_badarg_{fam}"] += 1
            continue
        new_args = []
        if fam == "memset":
            vtype, vval = vb.parse_typed_operand(site["args"][1])
            if vtype is None:
                stats[f"skipped_badarg_{fam}"] += 1
                continue
            val_text = _adapt_int_arg(vtype, vval, 8,
                                      inserts_before_call[idx], indent, ctr,
                                      tracer.all_ssa)
            new_args = [f"ptr {dst}", val_text]
        else:
            src = ptr_token_for(site["args"][1], idx, indent)
            if src is None:
                stats[f"skipped_badarg_{fam}"] += 1
                continue
            new_args = [f"ptr {dst}", f"ptr {src}"]
        ltype, lval = vb.parse_typed_operand(site["args"][2])
        if ltype is None:
            stats[f"skipped_badarg_{fam}"] += 1
            continue
        len_text = _adapt_int_arg(ltype, lval, 64,
                                  inserts_before_call[idx], indent, ctr,
                                  tracer.all_ssa)
        new_args.append(len_text)
        new_args.append("i1 false")
        new_line = (f"{indent}call void @{intr_name}"
                    f"({', '.join(new_args)}){site['suffix']}")
        replacements[idx] = new_line
        stats[f"sites_{fam}"] += 1
        # return-value handling
        if site["result"]:
            res = site["result"]
            pat = word_pat(res)
            used = any(pat.search(vb.strip_comment(l2))
                       for j, l2 in enumerate(lines) if j != idx)
            if not used:
                stats["ret_dropped_unused"] += 1
            else:
                ret_toks = cp.split_ws_top(site["prefix"])
                ret = ret_toks[-1] if ret_toks else "void"
                if ret == "ptr":
                    subst[res] = dst
                    subst_def_lines.add(idx)
                    stats["ret_substituted_dst"] += 1
                    # dst temp (if any) is defined before the call, so
                    # substituting it for res at later uses is valid.
                elif vb.is_int_type(ret):
                    if ret == "i64":
                        inserts_after_call[idx].append(
                            f"{indent}{res} = ptrtoint ptr {dst} to i64")
                    else:
                        tmp = fresh_tmp("ret")
                        inserts_after_call[idx].append(
                            f"{indent}{tmp} = ptrtoint ptr {dst} to i64")
                        inserts_after_call[idx].append(
                            f"{indent}{res} = trunc i64 {tmp} to {ret}")
                    stats["ret_redefined_ptrtoint"] += 1
                else:
                    stats["ret_unhandled"] += 1
                    replacements.pop(idx, None)
                    stats[f"sites_{fam}"] -= 1

    if not replacements:
        return text, dict(stats)

    # assemble: tracer inserts (before def line) + call inserts + line
    out = []
    for i, line in enumerate(lines):
        out.extend(tracer.inserts_before.get(i, []))
        out.extend(inserts_before_call.get(i, []))
        new_line = replacements.get(i, line)
        if subst and i not in subst_def_lines:
            for old, tok in subst.items():
                new_line = word_pat(old).sub(tok, new_line)
        out.append(new_line)
        out.extend(inserts_after_call.get(i, []))
    new_text = "\n".join(out) + "\n"

    # declare surgery
    for fam in families:
        if stats.get(f"sites_{fam}", 0) == 0:
            continue
        intr_name, decl_params = FAMILIES[fam]
        # remove the libc declare when nothing references it any more
        # (the declare line itself must not count as a reference)
        dlines = new_text.splitlines()
        decl_idx = -1
        for i, l in enumerate(dlines):
            if l.strip().startswith("declare "):
                h = cv2.parse_header(l)
                if h and h["name"] == fam:
                    decl_idx = i
                    break
        rest = "\n".join(l for j, l in enumerate(dlines) if j != decl_idx)
        if decl_idx >= 0 and not re.search(
                r"(?<![\w.])@" + re.escape(fam)
                + r"(?![A-Za-z0-9_.$-])", rest):
            del dlines[decl_idx]
            new_text = "\n".join(dlines) + "\n"
            stats[f"declare_removed_{fam}"] += 1
        if not re.search(r"@" + re.escape(intr_name) + r"\s*\(", new_text):
            pass  # call lines reference it; declare handled below
        if f"declare void @{intr_name}(" not in new_text:
            decl = f"declare void @{intr_name}({decl_params})"
            dlines = new_text.splitlines()
            ins = next((i for i, l in enumerate(dlines)
                        if l.strip().startswith("define ")), len(dlines))
            dlines.insert(ins, decl)
            new_text = "\n".join(dlines) + "\n"
            stats[f"declare_added_{intr_name}"] += 1
    for k, v in tracer.stats.items():
        stats[k] += v
    return new_text, dict(stats)

def called_families(text):
    """({libc families called}, {intrinsic families called}) for a text."""
    libc, intr = set(), set()
    for _idx, site in vb.find_call_sites(text.splitlines()):
        if site["name"] in FAMILIES:
            libc.add(site["name"])
        elif site["name"] in INTR_TO_FAMILY:
            intr.add(INTR_TO_FAMILY[site["name"]])
    return libc, intr

# ---------------------------------------------------------------------------
# One-step driver: base canonicalization -> v2 -> v2b -> v2c
# ---------------------------------------------------------------------------


def collect_dead_scan_bc_paths(manifest):
    """Bitcode files for the dead-parameter scan (direct objects plus
    archive members -- the pilot v2b ``collect_case_bcs`` semantics)."""
    if not isinstance(manifest, dict):
        return []
    build_dir = manifest.get("build_dir") or ""
    paths = []
    seen = set()

    def add(rel):
        if not rel:
            return
        p = rel if os.path.isabs(rel) else os.path.join(build_dir, rel)
        if p not in seen and os.path.exists(p):
            seen.add(p)
            paths.append(p)

    for ent in manifest.get("direct_objects", []) or []:
        add(ent.get("gt_bc"))
    for arch in (manifest.get("archives") or {}).values():
        for ent in arch.get("members", []) or []:
            add(ent.get("gt_bc"))
    return paths


def exported_dynsyms(elf_paths):
    """Defined FUNC names in the ``.dynsym`` of any given ELF file(s)
    (usually empty for executables; ``main`` is excluded by callers)."""
    names = set()
    if isinstance(elf_paths, (str, os.PathLike)):
        elf_paths = [elf_paths]
    for path in elf_paths or []:
        if not path:
            continue
        try:
            with open(path, "rb") as fh:
                elf = ELFFile(fh)
                dyn = elf.get_section_by_name(".dynsym")
                if dyn:
                    for s in dyn.iter_symbols():
                        if s["st_shndx"] != "SHN_UNDEF" and s["st_info"]["type"] == "STT_FUNC":
                            names.add(s.name.split("@")[0])
        except Exception:
            pass
    return names


def _write_text(path, text):
    with open(path, "w") as fh:
        fh.write(text)


def _type_byte_size(t):
    """Byte size of a simple LLVM type, or None when unknown."""
    t = (t or "").strip()
    m = re.fullmatch(r"i(\d+)", t)
    if m:
        return (int(m.group(1)) + 7) // 8
    simple = {"half": 2, "bfloat": 2, "float": 4, "double": 8, "ptr": 8,
              "fp128": 16, "x86_fp80": 16, "ppc_fp128": 16}
    if t in simple:
        return simple[t]
    m = re.fullmatch(r"\[(\d+) x i8\]", t)
    if m:
        return int(m.group(1))
    if t.startswith("<") and t.endswith(">"):
        # Vector ABI sizes/alignments are target- and datalayout-dependent;
        # refuse instead of guessing them.
        return None
    return None

_SSA_TOK = r'%("[^"]+"|[A-Za-z0-9_.$-]+)'

def _tok_present(line, tok):
    return re.search(re.escape(tok) + r"(?![A-Za-z0-9_.$-])", line) is not None


_MAX_SLICE_ALIGN = 4096


def _is_valid_align(n):
    return isinstance(n, int) and n > 0 and (n & (n - 1)) == 0


def _next_pow2(n):
    if not isinstance(n, int) or n <= 1:
        return 1
    return 1 << (n - 1).bit_length()


def _slot_align_for(size, aligns):
    """Sound slot alignment: max(next_pow2(size), valid explicit aligns)."""
    al = max(1, _next_pow2(size if isinstance(size, int) else 1))
    for a in aligns or ():
        if _is_valid_align(a):
            al = max(al, a)
    return al


def _parse_mem_access_line(core):
    """Parse a simple LLVM load/store line, or None.

    Handles an optional ``%res = `` prefix, ``volatile``/``atomic`` flags
    (reported separately), the pointer operand token and explicit
    ``align N`` values.  Only single-line memory instructions are handled.
    """
    s = strip_comment(core)
    dm = DEF_RE.match(s)
    res = None
    if dm:
        res = dm.group(2)
        s = dm.group(3).strip()
    else:
        s = s.strip()
    m = re.match(r'^(load|store)\b\s*(.*)$', s)
    if not m:
        return None
    kind = m.group(1)
    rest = m.group(2).strip()
    volatile = False
    atomic = False
    while True:
        fm = re.match(
            r'^(volatile|atomic|syncscope\s*\([^)]*\))\s+', rest)
        if not fm:
            break
        word = fm.group(1)
        if word == "volatile":
            volatile = True
        elif word == "atomic":
            atomic = True
        rest = rest[fm.end():]
    parts = split_top_level(rest)
    if len(parts) < 2:
        return None
    first = parts[0].strip()
    second = parts[1].strip()
    pm = re.match(
        r'^ptr(?:\s+addrspace\(\s*\d+\s*\))?\s+('
        + _SSA_TOK + r')(?![A-Za-z0-9_.$-])', second)
    ptr_tok = pm.group(1) if pm else None
    aligns = [int(x) for x in re.findall(r'\balign\s+(\d+)\b', s)]
    return {
        "kind": kind, "result": res, "volatile": volatile,
        "atomic": atomic, "first": first, "ptr_part": second,
        "value_part": first if kind == "store" else None,
        "ptr_tok": ptr_tok, "aligns": aligns,
    }


def _parse_gep_rhs(rhs):
    """Return (base_tok, zero_offset) for a GEP RHS, or None.

    ``zero_offset`` is True only when every index operand is the constant
    zero; otherwise False (non-zero or dynamic offset).  The base token is
    still returned so callers can track non-zero aliases conservatively.
    """
    m = re.match(r'^getelementptr\b\s*(.*)$', (rhs or "").strip())
    if not m:
        return None
    rest = m.group(1).strip()
    while True:
        fm = re.match(
            r'^(?:inbounds|nuw|nusw|inrange\s*\([^)]*\))\b\s*', rest)
        if not fm:
            break
        rest = rest[fm.end():]
    segs = split_top_level(rest)
    if len(segs) < 2:
        return None
    pm = re.match(
        r'^ptr(?:\s+addrspace\(\s*\d+\s*\))?\s+('
        + _SSA_TOK + r')(?![A-Za-z0-9_.$-])', segs[1].strip())
    if not pm:
        return None
    base = pm.group(1)
    idxs = segs[2:]
    if not idxs:
        return base, False
    for seg in idxs:
        ty, val = parse_typed_operand(seg)
        if ty is None or val is None:
            return base, False
        if not re.fullmatch(r'i\d+', ty.strip()):
            return base, False
        if parse_int_literal(val) != 0:
            return base, False
    return base, True


def _sub_ssa_tok(line, old, new):
    """Replace an SSA token (with boundary checks) throughout a line."""
    return re.sub(
        r"(?<![A-Za-z0-9_.$-])" + re.escape(old)
        + r"(?![A-Za-z0-9_.$-])",
        lambda _m: new, line)


def _default_int_align(bits):
    if bits <= 0:
        return 1
    nbytes = (bits + 7) // 8
    return min(8, _next_pow2(nbytes))


def _parse_datalayout_info(datalayout):
    ptr_size = 8
    int_aligns = {}
    float_aligns = {}
    for tok in (datalayout or "").replace(" ", "-").split("-"):
        if not tok:
            continue
        if tok.startswith("p:"):
            parts = tok.split(":")
            if len(parts) >= 2 and parts[1].isdigit():
                ptr_size = max(1, int(parts[1]) // 8)
        elif re.fullmatch(r"i\d+:\d+", tok):
            m = re.fullmatch(r"i(\d+):(\d+)", tok)
            int_aligns[int(m.group(1))] = max(1, int(m.group(2)) // 8)
        elif re.fullmatch(r"f\d+:\d+", tok):
            m = re.fullmatch(r"f(\d+):(\d+)", tok)
            float_aligns[int(m.group(1))] = max(1, int(m.group(2)) // 8)
    return ptr_size, int_aligns, float_aligns


def _llvm_type_size_align(ty, type_defs, ptr_size=8, int_aligns=None,
                          float_aligns=None, _seen=None):
    """(alloc_size, abi_align) for a simple/named LLVM type, or None."""
    t = (ty or "").strip()
    int_aligns = int_aligns or {}
    float_aligns = float_aligns or {}
    _seen = _seen or set()
    if not t:
        return None
    if t.startswith("%"):
        if t in _seen:
            return None
        defn = (type_defs or {}).get(t)
        if defn is None:
            return None
        return _llvm_type_size_align(
            defn, type_defs, ptr_size, int_aligns, float_aligns,
            _seen | {t})
    if t == "ptr":
        return ptr_size, ptr_size
    m = re.fullmatch(r"i(\d+)", t)
    if m:
        bits = int(m.group(1))
        size = max(1, (bits + 7) // 8)
        align = int_aligns.get(bits, _default_int_align(bits))
        return ((size + align - 1) // align) * align, align
    fsizes = {"half": 2, "bfloat": 2, "float": 4, "double": 8,
              "fp128": 16, "x86_fp80": 16, "ppc_fp128": 16}
    if t in fsizes:
        size = fsizes[t]
        key = {"half": 16, "bfloat": 16, "float": 32, "double": 64,
               "fp128": 128, "x86_fp80": 80, "ppc_fp128": 128}[t]
        align = float_aligns.get(key, size)
        return ((size + align - 1) // align) * align, align
    if t.startswith("[") and t.endswith("]"):
        inner = t[1:-1].strip()
        am = re.match(r"^(\d+)\s+x\s+(.+)$", inner)
        if not am:
            return None
        elem = _llvm_type_size_align(
            am.group(2), type_defs, ptr_size, int_aligns, float_aligns,
            _seen)
        if elem is None:
            return None
        return int(am.group(1)) * elem[0], elem[1]
    packed = t.startswith("<{") and t.endswith("}>")
    if packed or (t.startswith("{") and t.endswith("}")):
        inner = t[2:-2] if packed else t[1:-1]
        fields = split_top_level(inner) if inner.strip() else []
        offset = 0
        max_align = 1
        for field in fields:
            fr = _llvm_type_size_align(
                field, type_defs, ptr_size, int_aligns, float_aligns,
                _seen)
            if fr is None:
                return None
            fsize, falign = fr
            if packed:
                falign = 1
            offset = ((offset + falign - 1) // falign) * falign
            offset += fsize
            max_align = max(max_align, falign)
        if not packed:
            offset = ((offset + max_align - 1) // max_align) * max_align
        return offset, max_align
    if t.startswith("<") and t.endswith(">"):
        # Vector ABI alignment is target-specific and not safely derivable
        # from the datalayout fields parsed here; reject the oracle.
        return None
    return None


def _parse_gt_escaped_allocas(gt_text, gt_name):
    """Escaping GT local alloca size/align oracle (one or more objects).

    Strictly conservative: returns a list of specs when every local
    ``alloca`` object that provably escapes is passed to a non-lifetime
    call at offset 0, stored as a pointer value at offset 0, or returned
    at offset 0, and its constant byte size and alignment are
    unambiguous.  Each spec records the escaping call features
    ``(callee_name, arg_index)`` used to correlate the object with a
    lifted stack-frame offset.  Any alloca/alias token in an
    unrecognized instruction, or any escaping alias with a non-zero
    offset, rejects the oracle.  Returns None when there is no escaping
    local alloca or any guard fails.
    """
    if not gt_text or not gt_name:
        return None
    lines = gt_text.splitlines()
    datalayout = ""
    type_defs = {}
    for line in lines:
        s = strip_comment(line)
        if s.startswith("target datalayout"):
            dm = re.search(r'"([^"]*)"', s)
            if dm:
                datalayout = dm.group(1)
            continue
        tm = re.match(r'^\s*(%[^\s=]+)\s*=\s*type\s+(.+?)\s*$', s)
        if tm:
            type_defs[tm.group(1)] = tm.group(2).strip()
    ptr_size, int_aligns, float_aligns = _parse_datalayout_info(datalayout)
    body = None
    for i, line in enumerate(lines):
        if not line.lstrip().startswith("define "):
            continue
        h = parse_header(line)
        if not h or h.get("name") != gt_name:
            continue
        j = i + 1
        body = []
        while j < len(lines) and lines[j].strip() != "}":
            body.append(lines[j])
            j += 1
        if j >= len(lines):
            return None
        break
    if body is None:
        return None
    alloca_re = re.compile(
        r'^\s*(?P<tok>' + _SSA_TOK + r')\s*=\s*alloca\s+(?P<rest>.+?)\s*$')
    allocas = {}
    alloca_idxs = set()
    for rel, line in enumerate(body):
        core = strip_comment(line)
        am = alloca_re.match(core)
        if not am:
            continue
        tok = am.group("tok")
        rest = am.group("rest").strip()
        if re.search(r'\b(?:inalloca|swifterror)\b', rest):
            return None
        if re.search(r'\baddrspace\b', rest):
            asm = re.search(r'\baddrspace\s*\(\s*(\d+)\s*\)', rest)
            if not asm or int(asm.group(1)) != 0:
                return None
        segs = split_top_level(rest)
        if not segs:
            return None
        ty = segs[0].strip()
        align = None
        count = 1
        unknown_count = False
        for seg in segs[1:]:
            s = seg.strip()
            alm = re.match(r'^align\s+(\d+)$', s)
            if alm:
                align = int(alm.group(1))
                continue
            if re.match(r'^addrspace\s*\(\s*\d+\s*\)$', s):
                continue
            if s.startswith("!annotate"):
                continue
            tyval = parse_typed_operand(s)
            if tyval[0] and re.match(r'^i\d+$', tyval[0]):
                n = parse_int_literal(tyval[1] or "")
                if n is None or n < 0:
                    unknown_count = True
                else:
                    count = n
        if align is not None and not _is_valid_align(align):
            return None
        szinfo = _llvm_type_size_align(
            ty, type_defs, ptr_size, int_aligns, float_aligns)
        size = None
        default_align = None
        if szinfo is not None:
            default_align = szinfo[1]
            if not unknown_count:
                size = szinfo[0] * count
        allocas[tok] = {"type": ty, "size": size, "align": align,
                        "default_align": default_align,
                        "idx": rel}
        alloca_idxs.add(rel)
    if not allocas:
        return None
    alias_ops = {"bitcast", "addrspacecast", "freeze", "select", "phi"}
    aliases = {tok: {(tok, 0)} for tok in allocas}

    def _aliases_in_text(text):
        out = set()
        for mm in re.finditer(_SSA_TOK, text):
            tok = mm.group(0)
            if tok in aliases:
                out |= aliases[tok]
        return out

    def _line_has_alias(text):
        for mm in re.finditer(_SSA_TOK, text):
            if mm.group(0) in aliases:
                return True
        return False

    changed = True
    rounds = 0
    max_rounds = len(body) + 2
    while changed:
        changed = False
        rounds += 1
        if rounds > max_rounds:
            # Guard against any unforeseen cyclic offset growth: the
            # oracle is optional, so conservatively reject it.
            return None
        for rel, line in enumerate(body):
            if rel in alloca_idxs:
                continue
            core = strip_comment(line)
            dm = DEF_RE.match(core)
            if not dm:
                continue
            res = dm.group(2)
            rhs = dm.group(3).strip()
            if res in allocas:
                continue
            first = rhs.split(None, 1)[0] if rhs else ""
            new = set()
            if first == "getelementptr":
                gep = _parse_gep_rhs(rhs)
                if gep is None:
                    continue
                base, zero_off = gep
                for (r, off) in aliases.get(base, set()):
                    if zero_off and off is not None:
                        new.add((r, off))
                    else:
                        new.add((r, None))
            elif first in alias_ops:
                new = _aliases_in_text(rhs)
            if new and new != aliases.get(res, set()):
                aliases[res] = new
                changed = True

    escaped_offsets = {}
    escape_sites = {}

    def _record_escape(entries, feature=None):
        for (root, off) in entries:
            if root not in allocas or off is None or off != 0:
                return False
            escaped_offsets.setdefault(root, set()).add(off)
            if feature is not None:
                escape_sites.setdefault(root, set()).add(feature)
        return True

    const_expr_re = re.compile(
        r'(?<![@%A-Za-z0-9_.$-])'
        r'(?:getelementptr|bitcast|addrspacecast|ptrtoint|inttoptr)\b')
    for rel, line in enumerate(body):
        if rel in alloca_idxs:
            continue
        core = strip_comment(line)
        s = core.strip()
        if not s:
            continue
        if not _line_has_alias(core):
            continue
        dm = DEF_RE.match(core)
        res = dm.group(2) if dm else None
        rhs = dm.group(3).strip() if dm else s
        first = rhs.split(None, 1)[0] if rhs else ""
        if dm and res not in allocas:
            if first == "getelementptr":
                if _parse_gep_rhs(rhs) is not None and res in aliases:
                    continue
                return None
            if first in alias_ops:
                if res in aliases:
                    continue
                return None
        site = parse_call_site(core)
        if site is not None and site["name"].startswith(
                ("llvm.lifetime", "llvm.dbg.")):
            continue
        if re.search(r'\b(?:call|invoke|callbr)\b[^@]*\basm\b', core):
            return None
        if const_expr_re.search(core):
            return None
        if site is not None:
            arg_entries = set()
            arg_tokens = set()
            per_arg = []
            for ai, arg in enumerate(site["args"]):
                ae = set()
                atoks = set()
                for mm in re.finditer(_SSA_TOK, arg):
                    tok = mm.group(0)
                    if tok in aliases:
                        atoks.add(tok)
                        ae |= aliases[tok]
                per_arg.append((ai, atoks, ae))
                arg_tokens |= atoks
                arg_entries |= ae
            line_tokens = {mm.group(0) for mm in re.finditer(_SSA_TOK, core)
                           if mm.group(0) in aliases}
            if line_tokens != arg_tokens:
                return None
            for ai, _atoks, ae in per_arg:
                if not ae:
                    continue
                if not _record_escape(ae, (site["name"], ai)):
                    return None
            continue
        info = _parse_mem_access_line(core)
        if info is not None:
            if info["atomic"] or info["ptr_tok"] is None:
                return None
            ptr_tokens = {mm.group(0)
                          for mm in re.finditer(_SSA_TOK, info["ptr_part"])
                          if mm.group(0) in aliases}
            line_tokens = {mm.group(0) for mm in re.finditer(_SSA_TOK, core)
                           if mm.group(0) in aliases}
            if info["kind"] == "load":
                if line_tokens != ptr_tokens:
                    return None
                continue
            val_tokens = {mm.group(0)
                          for mm in re.finditer(_SSA_TOK, info["value_part"])
                          if mm.group(0) in aliases}
            if line_tokens != ptr_tokens | val_tokens:
                return None
            val_entries = set()
            for tok in val_tokens:
                val_entries |= aliases[tok]
            if not _record_escape(val_entries):
                return None
            continue
        if first == "ret":
            entries = set()
            for mm in re.finditer(_SSA_TOK, rhs):
                tok = mm.group(0)
                if tok in aliases:
                    entries |= aliases[tok]
            if entries and not _record_escape(entries):
                return None
            continue
        # Any other instruction (insertvalue/extractvalue, indirect call,
        # inline asm, callbr, atomicrmw/cmpxchg, ptrtoint, ...) using an
        # alloca or derived alias rejects the oracle conservatively.
        return None
    if not escaped_offsets:
        return None
    specs = []
    for root, info in sorted(allocas.items(), key=lambda kv: kv[1]["idx"]):
        if root not in escaped_offsets:
            continue
        size = info["size"]
        align = info["align"] if info["align"] is not None \
            else info["default_align"]
        if size is None or size <= 0 or not _is_valid_align(align):
            return None
        if escaped_offsets[root] != {0}:
            return None
        sites = sorted(
            escape_sites.get(root, set()),
            key=lambda f: (str(f[0]),
                           f[1] if isinstance(f[1], int) else -1))
        specs.append({"root": root, "type": info["type"], "size": size,
                      "align": align, "escape_sites": sites})
    if not specs:
        return None
    return specs


def _parse_gt_escaped_alloca(gt_text, gt_name):
    """Unique escaping GT local alloca size/align oracle, or None.

    Backwards-compatible single-object wrapper around
    :func:`_parse_gt_escaped_allocas`: returns the historical
    ``root/type/size/align`` dict only when exactly one local alloca
    escapes unambiguously, otherwise None.
    """
    specs = _parse_gt_escaped_allocas(gt_text, gt_name)
    if not specs or len(specs) != 1:
        return None
    spec = specs[0]
    return {"root": spec["root"], "type": spec["type"],
            "size": spec["size"], "align": spec["align"]}


def _validate_escaping_slice_ptrtoints(
        body, root, token_off, slices, N, root_align, alias_map, resolve,
        root_idx, gep_def_rels):
    """Validate every ptrtoint tainting *root* for route-A slicing.

    The only accepted shape is a slice-inside frame pointer converted with
    ``%res = ptrtoint ptr %tok to i64`` where *every* use of ``%res`` in
    the function is the value operand of a non-volatile, non-atomic
    ``store i64 %res, ptr %dst`` and ``%dst`` is a disjoint
    outside-slice token of the same frame whose slot has no load or other
    unsafe use.  Such a slot is split out and its dead stores (together
    with the ptrtoint) are removed by mem2reg/instcombine, so the
    pointer-to-integer value can never flow into a call, return, global,
    arithmetic, comparison, inttoptr, phi/select, or escaping memory.

    Returns ``(def_rels, store_rels, dst_tokens, dst_offsets)`` or None
    when any guard fails.  ``def_rels`` maps a ptrtoint instruction line
    index to ``(result_token, operand_token)``.
    """
    def _root_alias(tok):
        if alias_map is not None:
            return any(r == root for (r, _o) in alias_map.get(tok, set()))
        if tok == root or tok in token_off:
            return True
        rr = resolve(tok)
        return bool(rr and rr[0] == root)

    def_rels = {}
    for rel, line in enumerate(body):
        core = strip_comment(line)
        if "ptrtoint" not in core:
            continue
        if not any(_root_alias(mm.group(0))
                   for mm in re.finditer(_SSA_TOK, core)):
            continue
        dm = DEF_RE.match(core)
        if not dm:
            return None
        res = dm.group(2)
        rhs = dm.group(3).strip()
        pm = re.fullmatch(
            r'ptrtoint\s+ptr\s+(' + _SSA_TOK + r')\s+to\s+i64', rhs)
        if not pm:
            return None
        tok = pm.group(1)
        if tok not in token_off:
            return None
        off = token_off[tok]
        if not any(sl["S"] <= off < sl["E"] for sl in slices):
            return None
        if res in {v[0] for v in def_rels.values()}:
            return None
        def_rels[rel] = (res, tok)
    if not def_rels:
        # Root was reported ptrtoint-tainted, but no line could be
        # attributed to a valid slice-inside ptrtoint instruction.
        return None

    store_rels = {}
    dst_tokens = set()
    dst_offsets = set()
    for rel, (res, _tok) in def_rels.items():
        for urel, line in enumerate(body):
            if urel == rel:
                continue
            core = strip_comment(line)
            if not _tok_present(core, res):
                continue
            info = _parse_mem_access_line(core)
            if info is None or info["kind"] != "store":
                return None
            if info["volatile"] or info["atomic"]:
                return None
            ty, val = parse_typed_operand(info["value_part"] or "")
            if ty is None or ty.strip() != "i64" or val != res:
                return None
            pm = re.fullmatch(
                r'ptr\s+(' + _SSA_TOK + r')', info["ptr_part"].strip())
            if not pm:
                return None
            dst = pm.group(1)
            if info["ptr_tok"] != dst or dst not in token_off:
                return None
            doff = token_off[dst]
            if doff < 0 or doff + 8 > N:
                return None
            if not all(doff + 8 <= sl["S"] or doff >= sl["E"]
                       for sl in slices):
                return None
            line_toks = {mm.group(0) for mm in re.finditer(_SSA_TOK, core)
                         if mm.group(0) in token_off}
            if line_toks != {dst}:
                return None
            # Rebasing the slot to offset 0 must not strengthen (wash
            # away) an alignment promise the original frame cannot make.
            for a in info["aligns"]:
                if not _is_valid_align(a) or a > root_align \
                        or (a > 1 and doff % a != 0):
                    return None
            store_rels[urel] = dst
            dst_tokens.add(dst)
            dst_offsets.add(doff)

    # The destination slot must stay a write-only local spill: reject
    # loads, escaping uses, and any other instruction touching its token.
    for dst in dst_tokens:
        for urel, line in enumerate(body):
            if urel == root_idx or urel in gep_def_rels \
                    or urel in def_rels:
                continue
            core = strip_comment(line)
            if not _tok_present(core, dst):
                continue
            site = parse_call_site(core)
            if site is not None and site["name"].startswith(
                    ("llvm.lifetime", "llvm.dbg.")):
                # Existing first-pass lifetime/debug guards decide whether
                # these lines are dropped or rejected.
                continue
            if store_rels.get(urel) != dst:
                return None
    return def_rels, store_rels, dst_tokens, dst_offsets


def _plan_escaping_slice(body, root, alloca_info, geps, resolve,
                         dynamic_roots, ptrtoint_roots, escape_intervals,
                         unknown_escapes, gt_spec, existing_ssa,
                         drop_lifetime, root_align=None, alias_map=None,
                         gt_specs=None, escape_features=None):
    """Plan route-A escaping sub-object slicing for one frame root.

    Returns a dict with ``replacements``/``deletions``/``insertions``
    relative to *body*, plus diagnostics, or None when any soundness
    guard fails.  The caller applies the plan only after all guards
    succeed; verification failure later reverts the whole rewrite.

    The GT oracle may describe one or several escaping local objects.
    With multiple objects every lifted unknown-length escape offset must
    map unambiguously to one GT object by its ``(size, align)``
    geometry (when all GT objects share the same geometry) or by its
    escaping call ``(callee_name, arg_index)`` feature set.  Every
    resulting slice ``[S_i, S_i + G_i)`` must lie inside the frame and
    be strictly non-overlapping; known-size escape intervals and every
    ordinary load/store access must fall completely inside one slice or
    completely outside all slices.
    """
    if not alloca_info:
        return None
    spec_list = list(gt_specs) if gt_specs is not None \
        else ([gt_spec] if gt_spec else [])
    if not spec_list:
        return None
    if root in dynamic_roots:
        return None
    if root_align is None:
        root_align = alloca_info.get("align", 1)
    if not _is_valid_align(root_align):
        root_align = 1
    N = alloca_info["size"]
    root_idx = alloca_info["idx"]
    validated_specs = []
    for sp in spec_list:
        if not sp:
            return None
        G = sp.get("size")
        slice_align = sp.get("align")
        if not isinstance(G, int) or G <= 0:
            return None
        if not _is_valid_align(slice_align) \
                or slice_align > _MAX_SLICE_ALIGN:
            return None
        validated_specs.append(sp)
    unks = list(unknown_escapes.get(root, []) or [])
    if not unks:
        return None
    if any(not isinstance(o, int) for o in unks):
        return None
    if len(validated_specs) == 1:
        if len(set(unks)) != 1:
            return None
        S = unks[0]
        G = validated_specs[0]["size"]
        slots = [{"S": S, "G": G,
                  "align": validated_specs[0]["align"]}]
    else:
        lift_offs = sorted(set(unks))
        if len(lift_offs) != len(validated_specs):
            return None
        geos = {(sp["size"], sp["align"]) for sp in validated_specs}
        if len(geos) == 1:
            G, A = next(iter(geos))
            slots = [{"S": S, "G": G, "align": A}
                     for S in lift_offs]
        else:
            feat_map = (escape_features or {}).get(root, {}) or {}

            def _spec_features(sp):
                raw = sp.get("escape_sites")
                if not raw:
                    return frozenset()
                out = set()
                for f in raw:
                    if isinstance(f, (tuple, list)) and len(f) == 2:
                        out.add((f[0], f[1]))
                    elif isinstance(f, str):
                        out.add((f,))
                    else:
                        return None
                return frozenset(out)

            spec_feats = []
            for sp in validated_specs:
                sf = _spec_features(sp)
                if sf is None:
                    return None
                spec_feats.append(sf)
            off_feats = []
            for S in lift_offs:
                raw = feat_map.get(S, set()) or set()
                try:
                    off_feats.append(frozenset(raw))
                except TypeError:
                    return None
            assign = {}
            used = set()
            for i, Fi in enumerate(spec_feats):
                cands = [j for j, Fj in enumerate(off_feats)
                         if Fi == Fj]
                if len(cands) != 1 or cands[0] in used:
                    return None
                assign[i] = cands[0]
                used.add(cands[0])
            if len(used) != len(lift_offs):
                return None
            slots = []
            for i, sp in enumerate(validated_specs):
                S = lift_offs[assign[i]]
                slots.append({"S": S, "G": sp["size"],
                              "align": sp["align"]})
        slots.sort(key=lambda sl: sl["S"])
    for sl in slots:
        sl["E"] = sl["S"] + sl["G"]
        if sl["S"] < 0 or sl["G"] <= 0 or sl["E"] > N:
            return None
    prev_end = -1
    for sl in slots:
        if sl["S"] < prev_end:
            return None
        prev_end = sl["E"]
    if len(slots) == 1 and slots[0]["S"] == 0 and N == slots[0]["G"]:
        return None
    for (e0, e1) in escape_intervals.get(root, []) or []:
        if e0 < 0 or e1 < e0:
            return None
        if not any(sl["S"] <= e0 and e1 <= sl["E"] for sl in slots):
            return None

    def _slice_at(off):
        for i, sl in enumerate(slots):
            if sl["S"] <= off < sl["E"]:
                return i
        return None

    def _interval_slice(off, sz):
        for i, sl in enumerate(slots):
            if sl["S"] <= off and off + sz <= sl["E"]:
                return i
        return None

    def _overlaps_slice(off, sz):
        return any(off < sl["E"] and sl["S"] < off + sz
                   for sl in slots)

    token_off = {root: 0}
    root_gep_defs = {}
    for tok, g in geps.items():
        r = resolve(tok)
        if not r or r[0] != root:
            continue
        if g["offset"] is None or g["base"] != root:
            return None
        off = g["offset"]
        if off < 0 or off > N:
            return None
        token_off[tok] = off
        root_gep_defs[tok] = g
    gep_def_rels = {g["idx"] for g in root_gep_defs.values()}
    allowed_ptrtoint_def_rels = {}
    allowed_ptrtoint_store_rels = {}
    ptrtoint_dst_tokens = set()
    ptrtoint_dst_offsets = set()
    if root in ptrtoint_roots:
        checked = _validate_escaping_slice_ptrtoints(
            body, root, token_off, slots, N, root_align, alias_map,
            resolve, root_idx, gep_def_rels)
        if checked is None:
            return None
        (allowed_ptrtoint_def_rels, allowed_ptrtoint_store_rels,
         ptrtoint_dst_tokens, ptrtoint_dst_offsets) = checked
    # Explicit call-argument ``align N`` attributes on frame pointers
    # inside an escaping slice may assert stronger alignment than the
    # GT object (e.g. an O0 stack frame passed to ``llvm.memcpy`` with
    # ``align 16`` while the GT struct is align 8).  Raise the sliced
    # alloca's alignment only when every such assertion is provably
    # satisfied by the original frame and survives rebasing to S:
    # a valid power of two not exceeding the original alloca's
    # alignment, dividing both the original offset and the rebased
    # offset (``off - S``).  Rejecting otherwise avoids washing away
    # original alignment UB or introducing rebound alignment UB.
    for rel, line in enumerate(body):
        core = strip_comment(line)
        if rel == root_idx or rel in gep_def_rels:
            continue
        site = parse_call_site(core)
        if site is None or site["name"].startswith(
                ("llvm.lifetime", "llvm.dbg.")):
            continue
        for atext in site["args"]:
            inside = []
            for mm in re.finditer(_SSA_TOK, atext):
                tok = mm.group(0)
                if tok in token_off:
                    off = token_off[tok]
                    si = _slice_at(off)
                    if si is not None:
                        inside.append((off, si))
            if not inside:
                continue
            sis = {si for _off, si in inside}
            if len(sis) != 1:
                return None
            si = next(iter(sis))
            sl = slots[si]
            for am in re.finditer(r'\balign\s+(\d+)\b', atext):
                a = int(am.group(1))
                if not _is_valid_align(a) or a > root_align \
                        or a > _MAX_SLICE_ALIGN:
                    return None
                for off, _si in inside:
                    if off % a != 0 or (off - sl["S"]) % a != 0:
                        return None
                if a > sl["align"]:
                    sl["align"] = a
    replacements = {}
    deletions = set()
    insertions = {}
    token_subst = {}
    gep_rewrites = {}
    outside_accesses = collections.defaultdict(list)
    used_tokens = set()
    # First pass: validate every use of the frame and collect accesses.
    for rel, line in enumerate(body):
        core = strip_comment(line)
        toks_here = [t for t in token_off if _tok_present(core, t)]
        if not toks_here:
            continue
        if rel == root_idx or rel in gep_def_rels:
            continue
        if rel in allowed_ptrtoint_def_rels:
            _res, tok = allowed_ptrtoint_def_rels[rel]
            if set(toks_here) != {tok}:
                return None
            used_tokens.add(tok)
            continue
        stripped = core.strip()
        site = parse_call_site(core)
        if site is not None:
            name = site["name"]
            if name.startswith("llvm.lifetime"):
                if drop_lifetime:
                    deletions.add(rel)
                    continue
                for t in toks_here:
                    if _slice_at(token_off[t]) is None:
                        return None
                used_tokens.update(toks_here)
                continue
            if name.startswith("llvm.dbg."):
                continue
            if name.startswith("llvm.assume"):
                return None
            callee = name
            is_memop = callee.startswith(("llvm.memcpy", "llvm.memmove")) \
                or callee in ("memcpy", "memmove")
            is_memset = callee.startswith("llvm.memset") \
                or callee == "memset"
            arg_entries = []
            for ai, atext in enumerate(site["args"]):
                for mm in re.finditer(_SSA_TOK, atext):
                    tok = mm.group(0)
                    if tok in token_off:
                        off = token_off[tok]
                        arg_entries.append((ai, tok, off))
                        si = _slice_at(off)
                        if si is not None:
                            sl = slots[si]
                            for am in re.finditer(
                                    r'\balign\s+(\d+)\b', atext):
                                a = int(am.group(1))
                                if not _is_valid_align(a) \
                                        or a > sl["align"] \
                                        or a > _MAX_SLICE_ALIGN:
                                    return None
                                if a > 1 and (off - sl["S"]) % a != 0:
                                    return None
            if not arg_entries:
                return None
            if set(t for _a, t, _o in arg_entries) != set(toks_here):
                return None
            if (is_memop or is_memset) and len(site["args"]) >= 3:
                _st, sv = parse_typed_operand(site["args"][2])
                sz_int = parse_int_literal(sv) if _st is not None else None
                ptr_indices = [0, 1] if is_memop else [0]
                if sz_int is not None and sz_int >= 0:
                    for ai, _t, off in arg_entries:
                        if ai not in ptr_indices:
                            return None
                        if _interval_slice(off, sz_int) is None:
                            return None
                else:
                    for _ai, _t, off in arg_entries:
                        si = _slice_at(off)
                        if si is None or off != slots[si]["S"]:
                            return None
            else:
                for _ai, _t, off in arg_entries:
                    si = _slice_at(off)
                    if si is None or off != slots[si]["S"]:
                        return None
            used_tokens.update(t for _a, t, _o in arg_entries)
            continue
        if stripped.startswith("ret "):
            for t in toks_here:
                off = token_off[t]
                si = _slice_at(off)
                if si is None or off != slots[si]["S"]:
                    return None
            used_tokens.update(toks_here)
            continue
        info = _parse_mem_access_line(core)
        if info is not None:
            if info["volatile"] or info["atomic"]:
                return None
            if info["ptr_tok"] is None:
                return None
            val_toks = []
            if info["kind"] == "store":
                val_part = info["value_part"]
                ptr_part = info["ptr_part"]
                ty, _v = parse_typed_operand(val_part)
                if ty is None:
                    return None
                val_toks = [t for t in toks_here
                            if _tok_present(val_part, t)]
                if val_toks:
                    # A stored frame pointer is an escaping pointer use;
                    # only accept it at the start of an escaped slice.
                    for t in val_toks:
                        offv = token_off[t]
                        vsi = _slice_at(offv)
                        if vsi is None or offv != slots[vsi]["S"]:
                            return None
                dest_toks = [t for t in toks_here
                             if _tok_present(ptr_part, t)]
                if len(dest_toks) != 1:
                    return None
                if set(toks_here) != (set(dest_toks) | set(val_toks)):
                    return None
                dest = dest_toks[0]
                if info["ptr_tok"] != dest:
                    return None
                sz = _type_byte_size(ty)
                if sz is None:
                    return None
            else:
                if info["result"] is None:
                    return None
                ty = info["first"]
                sz = _type_byte_size(ty)
                if sz is None:
                    return None
                ptr_part = info["ptr_part"]
                dest_toks = [t for t in toks_here
                             if _tok_present(ptr_part, t)]
                if len(dest_toks) != 1:
                    return None
                if set(toks_here) != set(dest_toks):
                    return None
                dest = dest_toks[0]
                if info["ptr_tok"] != dest:
                    return None
            used_tokens.add(dest)
            off = token_off[dest]
            if off < 0 or off + sz > N:
                return None
            si = _interval_slice(off, sz)
            if si is not None:
                sl = slots[si]
                if val_toks and any(
                        _slice_at(token_off[t]) != si
                        for t in val_toks):
                    return None
                for a in info["aligns"]:
                    if not _is_valid_align(a) or a > sl["align"] \
                            or a > root_align:
                        return None
                    if a > 1 and (off % a != 0
                                  or (off - sl["S"]) % a != 0):
                        return None
            elif not _overlaps_slice(off, sz):
                outside_accesses[off].append(
                    {"rel": rel, "tok": dest, "ty": ty, "sz": sz,
                     "kind": info["kind"], "aligns": info["aligns"]})
            else:
                return None
            continue
        # Any other use of a frame pointer (phi/select/icmp/cast/...)
        # is rejected by the strict route-A guard.
        return None
    for doff in ptrtoint_dst_offsets:
        accs = outside_accesses.get(doff, [])
        if not accs or any(
                acc["rel"] not in allowed_ptrtoint_store_rels
                or acc.get("kind") != "store" for acc in accs):
            return None
    # Classify GEP tokens and verify all uses are covered.
    inside_geps = {}
    inside_gep_slices = {}
    outside_geps = {}
    for tok, off in token_off.items():
        if tok == root:
            continue
        si = _slice_at(off)
        if si is not None:
            inside_geps[tok] = off
            inside_gep_slices[tok] = si
        else:
            outside_geps[tok] = off
    root_slice = _slice_at(0)
    for _rel, (_res, tok) in allowed_ptrtoint_def_rels.items():
        if tok in inside_geps or (tok == root and root_slice is not None):
            continue
        return None
    for dst in ptrtoint_dst_tokens:
        if dst == root or dst in outside_geps:
            continue
        return None
    outside_group_toks = set()
    for accesses in outside_accesses.values():
        for acc in accesses:
            if acc["tok"] != root:
                outside_group_toks.add(acc["tok"])
    for tok in outside_geps:
        if tok in used_tokens and tok not in outside_group_toks:
            return None
    # Build outside independent-slot groups (including direct root
    # accesses at offset 0).  All accesses at one offset must have a
    # single width; the slot is a distinct non-overlapping object.
    local_ssa = set(existing_ssa)
    for sl in slots:
        if len(slots) == 1:
            base = f"{root}.slice"
        else:
            base = f"{root}.slice{sl['S']}"
        tok = base
        n = 0
        while tok in local_ssa:
            n += 1
            tok = f"{base}.x{n}"
        local_ssa.add(tok)
        sl["tok"] = tok
    slot_lines = []
    outside_slot_count = 0
    prev_end = -1
    for off in sorted(outside_accesses):
        accs = outside_accesses[off]
        sizes = {a["sz"] for a in accs}
        if len(sizes) != 1:
            return None
        load_types = {a["ty"] for a in accs if a["ty"].strip()}
        if len(load_types) != 1:
            return None
        ty = next(iter(load_types))
        sz = next(iter(sizes))
        # Outside slot intervals must not overlap each other.
        if off < prev_end:
            return None
        prev_end = off + sz
        slot = f"{root}.slot{off}"
        n = 0
        while slot in local_ssa:
            n += 1
            slot = f"{root}.slot{off}.x{n}"
        local_ssa.add(slot)
        align = _slot_align_for(
            sz, [a for acc in accs for a in acc.get("aligns", [])])
        slot_lines.append(
            f"{alloca_info['indent']}{slot} = alloca {ty}, align {align}")
        outside_slot_count += 1
        for acc in accs:
            rel = acc["rel"]
            ln = replacements.get(rel, body[rel])
            ln = re.sub(
                r"(ptr\s+)" + re.escape(acc["tok"])
                + r"(?![A-Za-z0-9_.$-])",
                lambda m, _s=slot: m.group(1) + _s, ln)
            replacements[rel] = ln
    # Token substitutions and GEP rebasing inside each escaped slice.
    if root_slice is not None:
        token_subst[root] = slots[root_slice]["tok"]
    for tok, off in inside_geps.items():
        si = inside_gep_slices[tok]
        sl = slots[si]
        k = off - sl["S"]
        if k == 0:
            token_subst[tok] = sl["tok"]
            deletions.add(root_gep_defs[tok]["idx"])
        else:
            g = root_gep_defs[tok]
            indent = re.match(r'^(\s*)', body[g["idx"]]).group(1)
            gep_rewrites[g["idx"]] = (
                f"{indent}{tok} = getelementptr inbounds nuw i8, ptr "
                f"{sl['tok']}, i64 {k}")
    for tok in outside_geps:
        if tok in root_gep_defs:
            deletions.add(root_gep_defs[tok]["idx"])
    # Apply token substitutions to every surviving non-special line.
    if token_subst:
        for rel, line in enumerate(body):
            if rel in deletions or rel == root_idx or rel in gep_rewrites:
                continue
            ln = replacements.get(rel, line)
            new_ln = ln
            for old, new in token_subst.items():
                new_ln = _sub_ssa_tok(new_ln, old, new)
            if new_ln != ln:
                replacements[rel] = new_ln
    replacements.update(gep_rewrites)
    # New slice allocas replace the old frame alloca; additional slice
    # allocas and outside slot allocas are inserted right after it.
    first_sl = slots[0]
    replacements[root_idx] = (
        f"{alloca_info['indent']}{first_sl['tok']} = alloca "
        f"[{first_sl['G']} x i8], align {first_sl['align']}")
    extra_slice_lines = [
        f"{alloca_info['indent']}{sl['tok']} = alloca "
        f"[{sl['G']} x i8], align {sl['align']}"
        for sl in slots[1:]]
    if extra_slice_lines or slot_lines:
        insertions[root_idx] = extra_slice_lines + slot_lines
    # Ensure no deleted/rebased token leaks into surviving code lines.
    gone_tokens = set(outside_geps)
    gone_tokens.add(root)
    for tok, off in inside_geps.items():
        si = inside_gep_slices[tok]
        if off == slots[si]["S"]:
            gone_tokens.add(tok)
    for rel, line in enumerate(body):
        if rel in deletions:
            continue
        core = strip_comment(replacements.get(rel, line))
        for tok in gone_tokens:
            if _tok_present(core, tok):
                return None
    for rel, line in replacements.items():
        if rel in deletions:
            continue
        for tok in gone_tokens:
            if _tok_present(strip_comment(line), tok):
                return None
    return {
        "replacements": replacements,
        "deletions": deletions,
        "insertions": insertions,
        "outside_slots": outside_slot_count,
        "slice_count": len(slots),
        "slices": [{"tok": sl["tok"], "esc_off": sl["S"],
                    "gt_size": sl["G"], "align": sl["align"]}
                   for sl in slots],
        "slice_tok": first_sl["tok"],
        "esc_off": first_sl["S"],
        "gt_size": first_sl["G"],
    }


def split_nonescaping_stack_slots(text, gt_name, gt_text=None):
    """Split strictly non-escaping spill slots out of a flat stack frame.

    For each ``%notdec_stack*`` ``alloca [N x i8]`` in ``@<gt_name>``
    that also escapes (its base is passed to a call), a constant-offset
    GEP slot ``[off, off+sz)`` is split into its own ``alloca`` when
    *every* use of the GEP is a simple ``load``/``store`` pointer
    operand of one consistent type/size,
    * the function contains no dynamic-offset (or chained) GEP from
      that frame, and
    * the slot interval overlaps no known-size escape interval
      (``memcpy``/``memset``/``memmove`` with a constant length) and
      does not overlap or follow an unknown-length escaping pointer
      (an unknown pointer at ``esc_off`` may observe any bytes at or
      after ``esc_off``, so splitting such slots would let mem2reg
      delete initializing stores still visible to the callee).
    When the GT function has one or more unambiguous escaping local
    ``alloca`` objects of constant size/alignment and every strict
    guard holds (no dynamic/chained GEP escape; every ptrtoint
    tainting the frame is a slice-inside ``ptrtoint ... to i64`` whose
    result is used only by non-volatile/non-atomic ``store i64`` into
    a disjoint write-only outside-all-slices local slot; the lifted
    unknown-length escape offsets match the GT objects one-to-one and
    their intervals are pairwise strictly non-overlapping; all
    known-size escape intervals lie inside one slice; every remaining
    access either lies completely inside one slice or disjointly
    outside all slices and is safe to split out), each escaping
    sub-object is sliced into an independent ``alloca [gt_size x i8]``
    whose inside GEPs/call pointers are rebased to offset 0.  This
    aligns the local allocation block size/offset model Alive2
    observes at external calls.
    Slots in a non-escaping frame are also split when they carry a
    ``ptrtoint``/``inttoptr`` provenance roundtrip (``xrealloc``'s
    result slot), where promotion plus ``instcombine`` folds the
    roundtrip back to the original pointer.  The rewritten module is
    run through ``opt -passes=mem2reg,instcombine`` (promoting the
    split slots) and verified; any failure falls back to the
    When the top of a frame was entirely split spill slots, the
    remaining ``alloca`` is shrunk to the largest remaining extent
    (known escape intervals plus remaining accesses) and lifetime
    markers on it are dropped when the GT side has none, aligning
    the local-object size/liveness Alive2 compares against GT.
    Any failure falls back to the
    original text.
    """
    stats = {"slots_split": 0, "allocas_seen": 0}
    if not text:
        return text, stats
    lines = text.splitlines()
    spans = []
    i = 0
    while i < len(lines):
        if lines[i].lstrip().startswith("define "):
            h = parse_header(lines[i])
            j = i + 1
            while j < len(lines) and lines[j].strip() != "}":
                j += 1
            if h and h["name"] == gt_name and j < len(lines):
                spans.append((i, j))
            i = j + 1
            continue
        i += 1
    if not spans:
        return text, stats
    existing = set()
    for m in re.finditer(_SSA_TOK, text):
        existing.add(m.group(0))
    alloca_re = re.compile(
        r'^(\s*)(?P<tok>' + _SSA_TOK + r')\s*=\s*alloca\s+(?:inalloca\s+)?\[(?P<sz>\d+) x i8\]')
    gep_re = re.compile(
        r'^\s*(?P<res>' + _SSA_TOK + r')\s*=\s*getelementptr\s+'
        r'(?:(?:inbounds|nuw|nusw)\s+)*i8\s*,\s*ptr\s+'
        r'(?P<base>' + _SSA_TOK + r')\s*,\s*(?:i\d+)\s+(?P<idx>\S+)\s*$')
    total_planned = 0
    planned_slices = 0
    gt_specs = _parse_gt_escaped_allocas(gt_text, gt_name) if gt_text else None
    drop_lifetime = gt_text is not None and "@llvm.lifetime" not in gt_text
    alias_ops = {"bitcast", "addrspacecast", "select", "phi", "freeze",
                 "ptrtoint", "inttoptr", "insertvalue", "extractvalue"}
    # Process spans bottom-up so earlier indices stay valid.
    for span_start, span_end in sorted(spans, reverse=True):
        body = lines[span_start:span_end + 1]
        allocas = {}  # tok -> {idx, size, indent}
        for rel, line in enumerate(body):
            core = strip_comment(line)
            m = alloca_re.match(core)
            if m and "notdec_stack" in m.group("tok"):
                am = re.search(r'\balign\s+(\d+)\b', core[m.end():])
                align = int(am.group(1)) if am else 1
                if not _is_valid_align(align):
                    align = 1
                allocas[m.group("tok")] = {
                    "idx": rel, "size": int(m.group("sz")),
                    "indent": m.group(1) or "  ", "align": align}
        if not allocas:
            continue
        stats["allocas_seen"] += len(allocas)
        geps = {}  # tok -> {base, offset(int|None), idx}
        alloca_idxs = {a["idx"] for a in allocas.values()}
        for rel, line in enumerate(body):
            m = gep_re.match(strip_comment(line))
            if not m:
                continue
            tok, base, idxs = m.group("res"), m.group("base"), m.group("idx")
            if re.fullmatch(r"-?\d+", idxs):
                geps[tok] = {"base": base, "offset": int(idxs), "idx": rel}
            else:
                geps[tok] = {"base": base, "offset": None, "idx": rel}
        # Alias closure for frame roots and everything derived from them.
        alias_map = {root: {(root, 0)} for root in allocas}
        alias_def_rels = set(alloca_idxs)
        dynamic_roots = set()

        def _alias_tokens_in(text, _am=alias_map):
            return [mm.group(0) for mm in re.finditer(_SSA_TOK, text)
                    if mm.group(0) in _am]

        _conv_expr_re = re.compile(
            r'(?<![@%A-Za-z0-9_.$-])'
            r'(?:getelementptr|bitcast|addrspacecast|ptrtoint|inttoptr)\b')
        _conv_qual_re = re.compile(r'(?:inbounds|nuw|nusw)\b')

        def _balanced_region(text, open_idx):
            depth = 0
            in_str = False
            escaped = False
            for i in range(open_idx, len(text)):
                ch = text[i]
                if in_str:
                    if escaped:
                        escaped = False
                    elif ch == "\\":
                        escaped = True
                    elif ch == '"':
                        in_str = False
                    continue
                if ch == '"':
                    in_str = True
                elif ch == "(":
                    depth += 1
                elif ch == ")":
                    depth -= 1
                    if depth == 0:
                        return text[open_idx:i + 1]
            return text[open_idx:]

        def _conversion_operand_entries(text):
            """Alias entries appearing as operands of conversion/gep exprs.

            A line can contain both a constant expression such as
            ``ptrtoint (ptr @_init to i64)`` and an unrelated frame
            alias token (e.g. the destination of a ``store``).  Only
            alias tokens inside the conversion operand region count as
            an escape/derivation; the constant's operand does not.
            """
            out = set()
            for mm in _conv_expr_re.finditer(text):
                pos = mm.end()
                while True:
                    while pos < len(text) and text[pos].isspace():
                        pos += 1
                    qm = _conv_qual_re.match(text, pos)
                    if not qm:
                        break
                    pos = qm.end()
                if pos < len(text) and text[pos] == "(":
                    region = _balanced_region(text, pos)
                else:
                    # Instruction form (``ptrtoint ptr %p to i64`` or
                    # ``getelementptr ... ptr %p, ...``): all operands
                    # follow the keyword on this instruction line.
                    region = text[pos:]
                for tok in _alias_tokens_in(region):
                    out |= alias_map[tok]
            return out

        # Collect the recognized alias-defining instructions once.  The
        # closure is then a monotone worklist propagation: a loop-carried
        # ``phi ptr <-> getelementptr(phi, const)`` recurrence would make
        # a naive ``while changed`` loop add ``(root, o+c)`` forever.
        def_infos = []
        for rel, line in enumerate(body):
            if rel in alloca_idxs:
                continue
            core = strip_comment(line)
            dm = DEF_RE.match(core)
            if not dm:
                continue
            res = dm.group(2)
            rhs = dm.group(3).strip()
            if res in allocas:
                continue
            first = rhs.split(None, 1)[0] if rhs else ""
            if first == "getelementptr":
                if res in geps:
                    g = geps[res]
                    def_infos.append({
                        "rel": rel, "res": res, "kind": "gep",
                        "base": g["base"], "offset": g["offset"],
                        "deps": {g["base"]},
                        "offset_growing": (g["offset"] is None
                                           or g["offset"] != 0),
                    })
                else:
                    def_infos.append({
                        "rel": rel, "res": res, "kind": "gep_none",
                        "deps": {mm.group(0)
                                 for mm in re.finditer(_SSA_TOK, rhs)},
                        "offset_growing": True,
                    })
            elif first in alias_ops:
                def_infos.append({
                    "rel": rel, "res": res, "kind": "alias_op",
                    "deps": {mm.group(0)
                             for mm in re.finditer(_SSA_TOK, rhs)},
                    "offset_growing": False,
                })

        # Detect offset-accumulating cycles (phi/select/bitcast/... back
        # to a nonzero-offset GEP).  Such a loop walks a stack array with
        # a dynamic index; the root frame cannot be split safely.  Mark
        # every frame root that can reach such a recurrence as dynamic
        # before the offset closure starts, so no offset can ever grow
        # unboundedly.  Pure zero-offset alias cycles stay finite and
        # keep the original behavior.
        adj = {}
        radj = {}
        offset_nodes = set()
        nodes = set(allocas)
        for info in def_infos:
            res = info["res"]
            nodes.add(res)
            if info["offset_growing"]:
                offset_nodes.add(res)
            for dep in info["deps"]:
                nodes.add(dep)
                adj.setdefault(dep, set()).add(res)
                radj.setdefault(res, set()).add(dep)
        visited = set()
        order = []
        for start in nodes:
            if start in visited:
                continue
            visited.add(start)
            stack = [(start, iter(adj.get(start, ())))]
            while stack:
                node, it = stack[-1]
                try:
                    nxt = next(it)
                except StopIteration:
                    stack.pop()
                    order.append(node)
                    continue
                if nxt not in visited:
                    visited.add(nxt)
                    stack.append((nxt, iter(adj.get(nxt, ()))))
        comp = {}
        bad_nodes = set()
        cid = 0
        for start in reversed(order):
            if start in comp:
                continue
            comp[start] = cid
            members = []
            stack = [start]
            while stack:
                u = stack.pop()
                members.append(u)
                for v in radj.get(u, ()):
                    if v not in comp:
                        comp[v] = cid
                        stack.append(v)
            cyclic = len(members) > 1 or any(
                m in adj.get(m, ()) for m in members)
            if cyclic and any(m in offset_nodes for m in members):
                bad_nodes.update(members)
            cid += 1
        if bad_nodes:
            ancestors = set(bad_nodes)
            stack = list(bad_nodes)
            while stack:
                u = stack.pop()
                for v in radj.get(u, ()):
                    if v not in ancestors:
                        ancestors.add(v)
                        stack.append(v)
            dynamic_roots.update(r for r in ancestors if r in allocas)

        rev_deps = {}
        for idx, info in enumerate(def_infos):
            for dep in info["deps"]:
                rev_deps.setdefault(dep, []).append(idx)
        queue = collections.deque()
        queued = set()

        def _enqueue(tok):
            if tok not in queued:
                queued.add(tok)
                queue.append(tok)

        def _mark_root_dynamic(root):
            if root in dynamic_roots:
                return
            dynamic_roots.add(root)
            for tok, entries in list(alias_map.items()):
                if any(r == root and o is not None for (r, o) in entries):
                    normalized = {(r, None) if r == root else (r, o)
                                  for (r, o) in entries}
                    alias_map[tok] = normalized
                    _enqueue(tok)

        def _eval_def(info):
            kind = info["kind"]
            if kind == "gep":
                offset = info["offset"]
                base_entries = list(alias_map.get(info["base"], ()))
                if offset is None:
                    return {(r, None) for (r, _o) in base_entries}
                new = set()
                for (r, o) in base_entries:
                    if o is None or r in dynamic_roots:
                        new.add((r, None))
                        continue
                    no = o + offset
                    rinfo = allocas.get(r)
                    if no < 0 or (rinfo is not None
                                  and no >= rinfo["size"]):
                        _mark_root_dynamic(r)
                        new.add((r, None))
                    else:
                        new.add((r, no))
                return new
            if kind == "gep_none":
                new = set()
                for tok in info["deps"]:
                    for (r, _o) in alias_map.get(tok, set()):
                        new.add((r, None))
                return new
            new = set()
            for tok in info["deps"]:
                new |= alias_map.get(tok, set())
            return new

        for tok in nodes:
            _enqueue(tok)
        updates = 0
        max_updates = max(100000,
                          len(body) * (len(allocas) + 1) * 16)
        aborted = False
        while queue and not aborted:
            tok = queue.popleft()
            queued.discard(tok)
            for di in rev_deps.get(tok, ()):
                info = def_infos[di]
                res = info["res"]
                new = _eval_def(info)
                if not new:
                    continue
                alias_def_rels.add(info["rel"])
                if new != alias_map.get(res, set()):
                    updates += 1
                    if updates > max_updates:
                        # Hard safety valve: on pathological input stop
                        # expanding and conservatively forbid splitting
                        # every frame root.
                        dynamic_roots.update(allocas)
                        for key, entries in list(alias_map.items()):
                            alias_map[key] = {
                                (r, None) if r in allocas else (r, o)
                                for (r, o) in entries}
                        queue.clear()
                        aborted = True
                        break
                    alias_map[res] = new
                    _enqueue(res)

        # Dynamic/chained or non-simple GEPs taint their root frame;
        # any other GEP form referencing an alias token taints as well.
        for tok, g in geps.items():
            if (g["offset"] is None or g["base"] in geps
                    or g["base"] not in allocas):
                for (r, _o) in (alias_map.get(tok, set())
                                | alias_map.get(g["base"], set())):
                    if r in allocas:
                        dynamic_roots.add(r)
        gep_line_idxs = {g["idx"] for g in geps.values()}
        for rel, line in enumerate(body):
            if rel in gep_line_idxs:
                continue
            core = strip_comment(line)
            if not re.search(r'\bgetelementptr\b', core):
                continue
            for (r, _o) in _conversion_operand_entries(core):
                if r in allocas:
                    dynamic_roots.add(r)

        ptrtoint_roots = set()
        for line in body:
            core = strip_comment(line)
            if "ptrtoint" not in core:
                continue
            for mm in re.finditer(_SSA_TOK, core):
                for (r, _o) in alias_map.get(mm.group(0), set()):
                    if r in allocas:
                        ptrtoint_roots.add(r)

        def _resolve(tok):
            entries = alias_map.get(tok)
            if entries and len(entries) == 1:
                return next(iter(entries))
            return None

        # Known-size escape intervals and escape existence per frame.
        escape_intervals = {root: [] for root in allocas}
        unknown_escapes = {root: [] for root in allocas}
        unknown_escape_sites = {
            root: collections.defaultdict(set) for root in allocas}
        base_escape_roots = set()

        def _add_unknown_escape(root, off, feature=None):
            base_escape_roots.add(root)
            unknown_escapes[root].append(off)
            if feature is not None:
                unknown_escape_sites[root][off].add(feature)

        def _taint_entries(entries):
            for (r, off) in entries:
                if r in allocas:
                    _add_unknown_escape(r, off)
                    dynamic_roots.add(r)

        for rel, line in enumerate(body):
            if rel in alias_def_rels:
                continue
            core = strip_comment(line)
            s = core.strip()
            if not s:
                continue
            tokens_here = []
            entries_here = set()
            for mm in re.finditer(_SSA_TOK, core):
                tok = mm.group(0)
                if tok in alias_map:
                    tokens_here.append(tok)
                    entries_here |= alias_map[tok]
            if not tokens_here:
                continue
            site = parse_call_site(core)
            if site is not None and site["name"].startswith(
                    ("llvm.lifetime", "llvm.dbg.")):
                continue
            if re.search(r'\b(?:call|invoke|callbr)\b[^@]*\basm\b', core):
                _taint_entries(entries_here)
                continue
            if _conversion_operand_entries(core):
                _taint_entries(entries_here)
                continue
            if site is not None:
                callee = site["name"]
                arg_entries = set()
                arg_tokens = set()
                per_arg = []
                for atext in site["args"]:
                    ae = set()
                    atoks = set()
                    for mm in re.finditer(_SSA_TOK, atext):
                        tok = mm.group(0)
                        if tok in alias_map:
                            atoks.add(tok)
                            ae |= alias_map[tok]
                    per_arg.append((atoks, ae))
                    arg_tokens |= atoks
                    arg_entries |= ae
                if set(tokens_here) != arg_tokens:
                    _taint_entries(entries_here)
                    continue
                is_memop = callee.startswith(("llvm.memcpy", "llvm.memmove")) \
                    or callee in ("memcpy", "memmove")
                is_memset = callee.startswith("llvm.memset") \
                    or callee == "memset"
                if (is_memop or is_memset) and len(site["args"]) >= 3:
                    _st, sv = parse_typed_operand(site["args"][2])
                    sz_int = (int(sv) if sv and
                              re.fullmatch(r"-?\d+", sv or "") else None)
                    ptr_indices = [0, 1] if is_memop else [0]
                    for ai, (_atoks, ae) in enumerate(per_arg):
                        if not ae:
                            continue
                        if ai in ptr_indices and sz_int is not None \
                                and sz_int >= 0:
                            for (r, off) in ae:
                                if r not in allocas:
                                    continue
                                base_escape_roots.add(r)
                                if isinstance(off, int):
                                    escape_intervals[r].append(
                                        (off, off + sz_int))
                                    unknown_escape_sites[r][off].add(
                                        (callee, ai))
                                else:
                                    unknown_escapes[r].append(None)
                        else:
                            for (r, off) in ae:
                                if r not in allocas:
                                    continue
                                _add_unknown_escape(
                                    r, off, (callee, ai))
                                if ai not in ptr_indices:
                                    dynamic_roots.add(r)
                    continue
                for ai, (_atoks, ae) in enumerate(per_arg):
                    for (r, off) in ae:
                        if r in allocas:
                            _add_unknown_escape(
                                r, off, (callee, ai))
                continue
            info = _parse_mem_access_line(core)
            if info is not None:
                if info["atomic"] or info["ptr_tok"] is None:
                    _taint_entries(entries_here)
                    continue
                ptr_tokens = {mm.group(0)
                              for mm in re.finditer(_SSA_TOK, info["ptr_part"])
                              if mm.group(0) in alias_map}
                if info["kind"] == "load":
                    if set(tokens_here) != ptr_tokens:
                        _taint_entries(entries_here)
                    continue
                val_tokens = {mm.group(0)
                              for mm in re.finditer(
                                  _SSA_TOK, info["value_part"])
                              if mm.group(0) in alias_map}
                if set(tokens_here) != ptr_tokens | val_tokens:
                    _taint_entries(entries_here)
                    continue
                val_entries = set()
                for tok in val_tokens:
                    val_entries |= alias_map[tok]
                for (r, off) in val_entries:
                    if r in allocas:
                        _add_unknown_escape(r, off)
                continue
            if re.match(r'^ret\b', s):
                for (r, off) in entries_here:
                    if r in allocas:
                        _add_unknown_escape(r, off)
                continue
            # Unrecognized instruction containing any frame/alias token:
            # conservatively taint the root and record an unknown escape.
            _taint_entries(entries_here)

        # Route-A escaping sub-object slice planning (strict guards).
        # The GT oracle describes one or more escaping local objects
        # (matched to this frame's escaping offsets), so only apply it
        # when at most one target frame root escapes.
        escaping_roots = {
            root for root in allocas
            if root in base_escape_roots or unknown_escapes.get(root)
            or escape_intervals.get(root)}
        slice_plans = {}
        if gt_specs and len(escaping_roots) <= 1:
            for root in escaping_roots:
                ainfo = allocas[root]
                plan = _plan_escaping_slice(
                    body, root, ainfo, geps, _resolve, dynamic_roots,
                    ptrtoint_roots, escape_intervals, unknown_escapes,
                    None, existing, drop_lifetime,
                    root_align=ainfo["align"], alias_map=alias_map,
                    gt_specs=gt_specs,
                    escape_features=unknown_escape_sites)
                if plan:
                    slice_plans[root] = plan
        # Per-GEP access classification.
        gep_info = {}  # tok -> {root, offset, accesses, bad}
        inttoptr_operands = set()
        for line in body:
            for mm in re.finditer(r"inttoptr\s+i\d+\s+(" + _SSA_TOK + r")\s+to\s+ptr", line):
                inttoptr_operands.add(mm.group(1))
        for tok, g in geps.items():
            if g["offset"] is None:
                continue
            res = _resolve(tok)
            if not res or res[0] not in allocas:
                continue
            if res[1] is None:
                continue
            accesses = []
            bad = False
            for rel, line in enumerate(body):
                core = strip_comment(line)
                if rel == g["idx"] or not _tok_present(core, tok):
                    continue
                lm = re.search(r"=\s*load\s+(?:volatile\s+)?(.+?),\s*ptr\s+"
                               + re.escape(tok) + r"(?![A-Za-z0-9_.$-])", core)
                sm = None
                if not lm:
                    sm = re.search(r"^\s*store\s+(?:volatile\s+)?(.+?),\s*ptr\s+"
                                   + re.escape(tok) + r"(?![A-Za-z0-9_.$-])", core)
                m = lm or sm
                if not m:
                    bad = True
                    break
                aligns = [int(x) for x in
                          re.findall(r'\balign\s+(\d+)\b', core)]
                if lm:
                    ty = m.group(1).strip()
                    dm = re.match(r"^\s*(" + _SSA_TOK + r")\s*=", core)
                    operand = dm.group(1) if dm else None
                    kind = "load"
                else:
                    toks = split_ws_top(m.group(1).strip())
                    ty = toks[0] if toks else ""
                    operand = toks[-1] if toks and toks[-1].startswith("%") else None
                    kind = "store"
                sz = _type_byte_size(ty)
                if sz is None:
                    bad = True
                    break
                accesses.append((rel, ty, sz, kind, operand, aligns))
            gep_info[tok] = {"root": res[0], "offset": res[1],
                             "accesses": accesses, "bad": bad,
                             "def_idx": g["idx"]}
        # Candidate groups by (root, offset).
        groups = {}
        for tok, info in gep_info.items():
            key = (info["root"], info["offset"])
            grp = groups.setdefault(key, {"root": info["root"],
                                          "offset": info["offset"],
                                          "load_types": set(), "store_types": set(),
                                          "sizes": set(), "roundtrip": False,
                                          "geps": set(), "accesses": [],
                                          "aligns": [], "bad": False})
            grp["geps"].add(tok)
            if info["bad"] or not info["accesses"]:
                grp["bad"] = True
            for rel, ty, sz, kind, operand, aligns in info["accesses"]:
                if kind == "load":
                    grp["load_types"].add(ty)
                    if operand in inttoptr_operands:
                        grp["roundtrip"] = True
                else:
                    grp["store_types"].add(ty)
                    # A store of a ptrtoint alone does not qualify a
                    # non-escaping slot for splitting: promotion only
                    # restores provenance when the load feeds an
                    # inttoptr that instcombine can fold (xrealloc).
                    # Splitting other spill slots merely churns pairs
                    # that were TIMEOUT into NEQ (rpl_mbrtowc).
                grp["sizes"].add(sz)
                grp["aligns"].extend(aligns)
                grp["accesses"].append((rel, tok, ty, sz, aligns))
        qualified = []
        for grp in groups.values():
            root, off = grp["root"], grp["offset"]
            if grp["bad"] or len(grp["sizes"]) != 1:
                continue
            if root in slice_plans:
                continue
            if root in dynamic_roots:
                continue
            if root not in base_escape_roots and not grp["roundtrip"]:
                continue
            sz = next(iter(grp["sizes"]))
            if off < 0 or off + sz > allocas[root]["size"]:
                continue
            if any(off < e1 and s1 < off + sz
                   for (e0, e1) in escape_intervals.get(root, [])
                   for s1 in [e0]):
                continue
            # Unknown-length escape pointer(s) can reach the escaped
            # object at/after their offset: never split a slot that
            # overlaps or follows the earliest such pointer, otherwise
            # mem2reg/instcombine deletes its initializing stores while
            # the callee still observes them through the frame pointer.
            if unknown_escapes.get(root):
                esc_offs = [o if isinstance(o, int) else 0
                            for o in unknown_escapes[root]]
                if off + sz > min(esc_offs):
                    continue
            grp["size"] = sz
            # Mixed load/store types of equal size (i64 store of a
            # ptrtoint, ptr load after ptr-lifting): prefer the load
            # type for the slot alloca; the slot is a distinct object
            # either way, so an escaping base cannot clobber it.
            if len(grp["load_types"]) == 1:
                grp["type"] = next(iter(grp["load_types"]))
            elif len(grp["store_types"]) == 1:
                grp["type"] = next(iter(grp["store_types"]))
            elif grp["load_types"]:
                grp["type"] = sorted(grp["load_types"])[0]
            else:
                grp["type"] = sorted(grp["store_types"])[0]
            qualified.append(grp)
        # Overlapping candidate intervals disqualify each other.
        keep = []
        for a in qualified:
            overlap = any(
                b is not a and b["root"] == a["root"]
                and a["offset"] < b["offset"] + b["size"]
                and b["offset"] < a["offset"] + a["size"]
                for b in qualified)
            if not overlap:
                keep.append(a)
        if not keep and not slice_plans:
            continue
        replacements = {}
        deletions = set()
        insertions = {}
        for root, plan in slice_plans.items():
            touched = (set(plan["replacements"]) | set(plan["deletions"])
                       | set(plan["insertions"]))
            if any(rel in replacements or rel in deletions
                   or rel in insertions for rel in touched):
                continue
            replacements.update(plan["replacements"])
            deletions.update(plan["deletions"])
            for rel, ins in plan["insertions"].items():
                insertions.setdefault(rel, []).extend(ins)
            n_slices = plan.get("slice_count", 1)
            planned_slices += n_slices
            total_planned += n_slices + plan.get("outside_slots", 0)
        # Per-root shrink/lifetime alignment (see docstring).
        split_roots = {g["root"] for g in keep}
        kept_geps = set()
        for g in keep:
            kept_geps |= g["geps"]
        shrink = {}
        for root in split_roots:
            if root in dynamic_roots or not escape_intervals.get(root):
                continue
            ends = [e1 for (_e0, e1) in escape_intervals[root]]
            blocked = False
            for _rel, line in enumerate(body):
                for pat in (r"=\s*load\s+(?:volatile\s+)?(.+?),\s*ptr\s+",
                            r"^\s*store\s+(?:volatile\s+)?(.+?),\s*ptr\s+"):
                    mm = re.search(pat + re.escape(root)
                                   + r"(?![A-Za-z0-9_.$-])", line)
                    if mm:
                        ty = mm.group(1).strip()
                        if "=" in line.split("load", 1)[0] and "load" in line:
                            pass
                        else:
                            ttoks = split_ws_top(ty)
                            ty = ttoks[0] if ttoks else ty
                        szb = _type_byte_size(ty)
                        if szb is None:
                            blocked = True
                        else:
                            ends.append(szb)
                        break
            for tok2, info2 in gep_info.items():
                if info2["root"] != root or tok2 in kept_geps:
                    continue
                if info2["bad"]:
                    blocked = True
                    break
                for (_r, _t, asz, _k, _o, _al) in info2["accesses"]:
                    ends.append(info2["offset"] + asz)
            if blocked or not ends:
                continue
            m_new = max(ends)
            if m_new < allocas[root]["size"] and any(
                    g["offset"] >= m_new for g in keep if g["root"] == root):
                shrink[root] = m_new
        if shrink:
            for root, m_new in shrink.items():
                aidx = allocas[root]["idx"]
                replacements[aidx] = re.sub(
                    r"\[\d+ x i8\]", f"[{m_new} x i8]", body[aidx], count=1)
            stats["allocas_shrunk"] = stats.get("allocas_shrunk", 0) + len(shrink)
        for grp in sorted(keep, key=lambda g: (g["root"], g["offset"])):
            root = grp["root"]
            slot = f"{root}.slot{grp['offset']}"
            n = 0
            while slot in existing:
                n += 1
                slot = f"{root}.slot{grp['offset']}.x{n}"
            existing.add(slot)
            align = _slot_align_for(grp["size"], grp.get("aligns", []))
            ainfo = allocas[root]
            insertions.setdefault(ainfo["idx"], []).append(
                f"{ainfo['indent']}{slot} = alloca {grp['type']}, align {align}")
            for rel, tok, _ty, _sz, _al in grp["accesses"]:
                new_line = re.sub(
                    r"(ptr\s+)" + re.escape(tok) + r"(?![A-Za-z0-9_.$-])",
                    r"\g<1>" + slot, replacements.get(rel, body[rel]))
                replacements[rel] = new_line
            for tok in grp["geps"]:
                deletions.add(gep_info[tok]["def_idx"])
            total_planned += 1
        if drop_lifetime:
            for rel, line in enumerate(body):
                if "@llvm.lifetime.start" in line or "@llvm.lifetime.end" in line:
                    if any(_tok_present(line, r) for r in split_roots):
                        deletions.add(rel)
                        replacements.pop(rel, None)
        new_body = []
        for rel, line in enumerate(body):
            if rel in deletions:
                continue
            new_body.append(replacements.get(rel, line))
            new_body.extend(insertions.get(rel, []))
        lines[span_start:span_end + 1] = new_body
    if not total_planned:
        return text, stats
    stats["slots_planned"] = total_planned
    rewritten = "\n".join(lines) + "\n"
    ok, mem_text, _err = opt_pass(rewritten, "mem2reg,instcombine", suffix="split")
    if ok and verify_text(mem_text)[0]:
        stats["slots_split"] = total_planned
        if planned_slices:
            stats["escaping_slices"] = planned_slices
        return mem_text, stats
    return text, stats

def _append_noreturn_attr(line):
    """Append a real ``noreturn`` attribute before any trailing comment."""
    code = strip_comment(line)
    comment = line[len(code):]
    new_code = code.rstrip() + " noreturn"
    if comment:
        return new_code + " " + comment
    return new_code


def sync_noreturn_declares(gt_text, li_text, names, gt_name):
    """Append ``noreturn`` to shared declarations on both sides.

    First scans declarations on both sides (comment/string-aware, with
    token-accurate attribute detection) and computes the names declared
    in *both* modules that lack ``noreturn`` on at least one side.  Only
    those shared declarations are rewritten; a name declared on just one
    side is never modified.  A name already carrying ``noreturn`` on one
    side is still synced to the other side.
    """
    stats = {"noreturn_synced": 0, "names": []}
    wanted = {n for n in (names or []) if n and n != gt_name}
    if not wanted:
        return gt_text, li_text, stats

    def _scan(txt):
        groups = _noreturn_attr_groups(txt)
        decls = {}
        for idx, line in enumerate(txt.splitlines()):
            _core, _masked, kind, suffix = _header_parts(line)
            if kind != "declare" or suffix is None:
                continue
            sig = parse_sig_line(strip_comment(line))
            if not sig:
                continue
            has_nr = _suffix_has_attr(suffix, "noreturn", groups)
            decls.setdefault(sig["name"], []).append((idx, has_nr))
        return decls

    gt_decls = _scan(gt_text)
    li_decls = _scan(li_text)
    shared = wanted & set(gt_decls) & set(li_decls)
    to_sync = sorted(
        n for n in shared
        if not all(has for _i, has in gt_decls[n])
        or not all(has for _i, has in li_decls[n]))
    if not to_sync:
        return gt_text, li_text, stats

    def _rewrite(txt, decls):
        lines = txt.splitlines()
        changed = False
        for name in to_sync:
            for idx, has_nr in decls.get(name, ()):
                if has_nr:
                    continue
                new_line = _append_noreturn_attr(lines[idx])
                if new_line != lines[idx]:
                    lines[idx] = new_line
                    changed = True
        if not changed:
            return txt
        return "\n".join(lines) + "\n"

    gt2 = _rewrite(gt_text, gt_decls)
    li2 = _rewrite(li_text, li_decls)
    stats["noreturn_synced"] = len(to_sync)
    stats["names"] = to_sync
    return gt2, li2, stats


# --- v2e stage: bounded same-module GT callee inlining -------------------
#
# Cluster 2 (Option B): in a stripped binary a single-predecessor
# tail-jump target may be merged into its caller, so the lifted (tgt)
# body already contains the callee's code while the GT (src) body still
# tail-calls an opaque declaration ``@callee``.  Alive2 then reports a
# false NEQ ("function did not return" on the source side).  This stage
# inlines GT's own definition of such a callee into the GT (src) module
# -- depth 1 only, never fabricated semantics -- when every guard below
# holds; any doubt skips the candidate and keeps the original GT text.

GT_TAIL_INLINE_MAX_INSTRS = 200

_GT_CALLEE_TEXT_CACHE = {}


def _gt_inline_instr_count(body_lines):
    """Instruction count of a define body (header/``}`` excluded)."""
    n = 0
    for line in body_lines:
        s = line.strip()
        if not s or s == "}" or s.startswith(";"):
            continue
        if s.startswith("#dbg"):
            continue
        if s.startswith("define "):
            continue
        # Basic-block label at column 0 (``entry:``, ``6:  ; preds ...``).
        if line and line[0] not in " \t" and re.match(
                r'^(?:"[^"]+"|[A-Za-z0-9_.$-]+):\s*(;.*)?$', s):
            continue
        n += 1
    return n


def _gt_inline_calls_in_function(text, func_name):
    """Direct callee names called from ``define @func_name`` in text."""
    out = []
    for name, body in split_functions(text):
        if name != func_name:
            continue
        for line in body:
            site = parse_call_site(line)
            if site:
                out.append(site["name"])
        break
    return out


def build_gt_definition_index(bc_paths, workers=8):
    """{func_name: sorted [bc_path, ...]} for defines in ``bc_paths``.

    Each bitcode is disassembled once (in parallel threads; llvm-dis is
    a subprocess) and only its ``define`` lines are parsed, so building
    the index for a whole case is far cheaper than a full analysis scan.
    """
    bcs = [p for p in (bc_paths or []) if p and os.path.exists(p)]
    index = collections.defaultdict(list)
    if not bcs:
        return {}

    def _names_for(bc):
        try:
            defines = align_mod.bc_defines(bc, llvm_dis=LLVM_DIS) or {}
            return bc, list(defines.keys())
        except Exception:
            return bc, []

    if workers and int(workers) > 1 and len(bcs) > 1:
        with concurrent.futures.ThreadPoolExecutor(
                max_workers=int(workers)) as ex:
            results = list(ex.map(_names_for, bcs))
    else:
        results = [_names_for(bc) for bc in bcs]
    for bc, names in results:
        for name in names:
            index[name].append(bc)
    return {k: sorted(v) for k, v in index.items()}


def _gt_inline_extract_text(callee, bc_path):
    """Stripped extracted GT text for one callee definition (cached)."""
    key = (bc_path, callee)
    if key in _GT_CALLEE_TEXT_CACHE:
        return _GT_CALLEE_TEXT_CACHE[key]
    text = ""
    if bc_path and os.path.exists(bc_path) and os.path.exists(LLVM_EXTRACT):
        fd, out_path = tempfile.mkstemp(suffix="_gtcallee.ll")
        os.close(fd)
        try:
            ok, _msg, _cmd = generate_gt_ll(callee, bc_path, out_path)
            if ok:
                with open(out_path) as fh:
                    text = fh.read()
        except Exception:
            text = ""
        finally:
            try:
                os.unlink(out_path)
            except OSError:
                pass
    _GT_CALLEE_TEXT_CACHE[key] = text
    return text


def _gt_inline_clean_text(text):
    """Drop ``#dbg_*`` records, then apply the v2 strip normalization."""
    if not text:
        return ""
    raw = "\n".join(
        l for l in text.splitlines() if not l.lstrip().startswith("#dbg"))
    cleaned, _stats = strip_text(raw + "\n")
    return cleaned


def _gt_inline_normalized(text):
    cleaned = _gt_inline_clean_text(text or "")
    return "\n".join(l.rstrip() for l in cleaned.splitlines()).strip()


def _gt_inline_resolve_texts(callee, gt_defs, gt_def_index, bc_paths,
                             bc_for_name):
    """Candidate extracted texts for ``callee`` plus a skip reason."""
    if gt_defs is not None and callee in gt_defs:
        value = gt_defs[callee]
        texts = [value] if isinstance(value, str) else list(value or [])
        texts = [t for t in texts if t]
        return texts, (None if texts else "extract_failed")
    if gt_def_index is not None:
        bcs = [bc for bc in (gt_def_index.get(callee) or []) if bc]
        if not bcs:
            return [], "no_gt_definition"
        texts = [_gt_inline_extract_text(callee, bc) for bc in bcs]
        texts = [t for t in texts if t]
        return texts, (None if texts else "extract_failed")
    if bc_paths:
        bcs = []
        for bc in bc_paths:
            if not bc or not os.path.exists(bc):
                continue
            try:
                defines = align_mod.bc_defines(bc, llvm_dis=LLVM_DIS) or {}
            except Exception:
                defines = {}
            if callee in defines:
                bcs.append(bc)
        if bcs:
            texts = [_gt_inline_extract_text(callee, bc) for bc in bcs]
            texts = [t for t in texts if t]
            return texts, (None if texts else "extract_failed")
        # Fall through to the DWARF/matched resolver: its bitcode is
        # authoritative for this callee even if the caller supplied an
        # incomplete bc_paths list.
    if bc_for_name is not None:
        try:
            bc = bc_for_name(callee)
        except Exception:
            bc = None
        if bc:
            text = _gt_inline_extract_text(callee, bc)
            return ([text] if text else []), (None if text else "extract_failed")
    return [], "no_gt_definition"


def _gt_inline_rename_tokens(text, global_renames, type_renames):
    """Rewrite renamed ``@global`` / ``%type`` tokens in one pass."""
    if not global_renames and not type_renames:
        return text
    pat = re.compile(r'@(?:"([^"]+)"|([A-Za-z0-9_.$-]+))'
                     r'|%("[^"]+"|[A-Za-z0-9_.$-]+)')

    def _repl(m):
        tok = m.group(0)
        if tok.startswith("@"):
            name = m.group(1) if m.group(1) is not None else m.group(2)
            if name in global_renames:
                return "@" + global_renames[name]
            return tok
        name = tok[1:].strip('"')
        if name in type_renames:
            return "%" + type_renames[name]
        return tok

    return pat.sub(_repl, text)


def _gt_inline_sig_compatible(h1, h2):
    if h1["ret"] != h2["ret"]:
        return False
    if [t for (t, _n) in h1["params"]] != [t for (t, _n) in h2["params"]]:
        return False
    if bool(h1["vararg"]) != bool(h2["vararg"]):
        return False
    c1, c2 = h1.get("cc"), h2.get("cc")
    if c1 and c2 and c1 != c2:
        return False
    return True


def _gt_inline_merge(gt_text, callee, callee_text):
    """Merge one extracted callee definition into the GT module text.

    Returns ``(ok, merged_text, reason, info)``.  Types, globals and
    inner declarations from the extracted module are inserted only when
    they do not conflict with the GT module: identical items are
    reused, TU-local (private/internal/unnamed) globals and named
    types with differing definitions are renamed to a fresh
    ``.gtinl`` copy (references rewritten), and any other conflict
    (external global, inner declaration signature, ...) fails the
    candidate so the caller keeps the original GT text.
    """
    cleaned = _gt_inline_clean_text(callee_text)
    defines = {}
    outside = []
    for name, body in split_functions(cleaned):
        if name is None:
            outside.extend(body)
        elif name in defines:
            return False, gt_text, "duplicate_extracted_define", {}
        else:
            defines[name] = body
    if set(defines.keys()) != {callee}:
        return False, gt_text, "extracted_defines_mismatch", {}
    body = defines[callee]
    if len(body) < 2 or body[-1].strip() != "}":
        return False, gt_text, "extracted_body_malformed", {}
    sig = parse_header(body[0])
    if sig is None or sig["kind"] != "define":
        return False, gt_text, "extracted_header_unparseable", {}
    instrs = _gt_inline_instr_count(body[1:-1])

    gt_types, gt_globals = {}, {}
    gt_define_headers = {}
    for line in gt_text.splitlines():
        if line.startswith("%") and " = type " in line:
            m = re.match(r'%("?)([A-Za-z0-9_.$-]+)\1\s*=', line)
            if m:
                gt_types[m.group(2)] = line.rstrip()
        elif line.startswith("@") and " = " in line:
            m = re.match(r'@("?)([A-Za-z0-9_.$-]+)\1\s*=', line)
            if m:
                gt_globals[m.group(2)] = line.rstrip()
        elif line.startswith("define "):
            h = parse_header(line)
            if h:
                gt_define_headers[h["name"]] = h
    gt_declares, gt_defines = header_map(gt_text)
    if callee in gt_defines:
        return False, gt_text, "already_defined_in_gt", {"instrs": instrs}
    decl = gt_declares.get(callee)
    if decl is not None and not _gt_inline_sig_compatible(decl, sig):
        return False, gt_text, "callee_sig_mismatch", {"instrs": instrs}

    used_names = set(gt_types) | set(gt_globals) | set(gt_declares) | set(gt_defines)

    def _fresh(base):
        cand = base + ".gtinl"
        i = 1
        while cand in used_names:
            cand = f"{base}.gtinl{i}"
            i += 1
        used_names.add(cand)
        return cand

    def _collapse(line):
        return collapse_spaces_outside_string(line.strip())

    type_inserts, seen_types = [], set()
    global_inserts, seen_globals = [], set()
    declare_inserts, inserted_declares = [], {}
    global_renames, type_renames = {}, {}
    for line in outside:
        s = line.strip()
        if not s:
            continue
        if s.startswith("%") and " = type " in s:
            m = re.match(r'%("?)([A-Za-z0-9_.$-]+)\1\s*=', s)
            if not m:
                continue
            name = m.group(2)
            if name in seen_types:
                continue
            seen_types.add(name)
            if name in gt_types:
                if _collapse(gt_types[name]) == _collapse(s):
                    continue
                # Named types are TU-local tags: a differing structure
                # under the same tag is a distinct type, copied renamed.
                type_renames[name] = _fresh(name)
            else:
                used_names.add(name)
            type_inserts.append(line.rstrip())
        elif s.startswith("@") and " = " in s and not s.startswith("declare "):
            m = re.match(r'@("?)([A-Za-z0-9_.$-]+)\1\s*=', s)
            if not m:
                continue
            name = m.group(2)
            if name in seen_globals:
                continue
            seen_globals.add(name)
            if name in gt_globals:
                if _collapse(gt_globals[name]) == _collapse(s):
                    continue
                # Only TU-local globals may be copied renamed: private /
                # internal linkage, or an unnamed (``@.str.*`` style)
                # name whose numbering is per-module.  A differing
                # external definition is one linked symbol with two
                # contents -- ambiguous, so skip the candidate.
                padded = " " + s.split("=", 1)[0] + " "
                if (" private " in padded or " internal " in padded
                        or name.startswith(".")):
                    global_renames[name] = _fresh(name)
                else:
                    return False, gt_text, "conflicting_global", {"instrs": instrs}
            else:
                used_names.add(name)
            global_inserts.append(line.rstrip())
        elif s.startswith("declare "):
            h = parse_header(s)
            if h is None:
                continue
            iname = h["name"]
            if iname == callee:
                continue
            existing = gt_declares.get(iname) or gt_define_headers.get(iname) \
                or inserted_declares.get(iname)
            if existing is not None:
                if not _gt_inline_sig_compatible(existing, h):
                    return False, gt_text, "conflicting_declare", {"instrs": instrs}
                continue
            used_names.add(iname)
            inserted_declares[iname] = h
            declare_inserts.append(line.rstrip())

    inserts = type_inserts + global_inserts + declare_inserts
    if global_renames or type_renames:
        inserts = [_gt_inline_rename_tokens(l, global_renames, type_renames)
                   for l in inserts]
        body = [_gt_inline_rename_tokens(l, global_renames, type_renames)
                for l in body]

    out_lines = []
    for line in gt_text.splitlines():
        if line.lstrip().startswith("declare "):
            h = parse_header(line)
            if h and h["name"] == callee:
                continue
        out_lines.append(line)
    if inserts:
        for i, line in enumerate(out_lines):
            if line.startswith("define "):
                out_lines[i:i] = inserts + [""]
                break
        else:
            out_lines.extend(inserts)
    out_lines.append("")
    out_lines.extend(body)
    merged = "\n".join(out_lines).rstrip() + "\n"
    info = {"instrs": instrs, "globals_added": len(global_inserts),
            "declares_added": len(declare_inserts),
            "globals_renamed": len(global_renames),
            "types_renamed": len(type_renames)}
    return True, merged, "", info


def apply_gt_tail_inline(gt_text, li_text, pair_func, bc_paths=None,
                         gt_def_index=None, gt_defs=None, bc_for_name=None,
                         max_instrs=GT_TAIL_INLINE_MAX_INSTRS):
    """Inline bounded same-module GT callees into the GT (src) module.

    A candidate is a direct callee of the GT pair function that the
    lifted (tgt) module does not call anywhere.  It is inlined (depth
    1, via ``alwaysinline``) only when GT bitcode provides exactly one
    definition of it (``gt_defs`` / ``gt_def_index`` / ``bc_paths`` /
    ``bc_for_name`` resolution, see ``_gt_inline_resolve_texts``), the
    definition is non-vararg, non-recursive (it calls neither itself
    nor the pair function), has at most ``max_instrs`` instructions,
    and its signature matches the GT declaration.  Every skipped
    candidate, failed merge/inline, or failed ``opt -passes=verify``
    leaves the GT text unchanged for that candidate.  Returns
    ``(gt_text, li_text, stats)``; the lifted text is never modified.
    """
    stats = collections.Counter()
    if not pair_func or not gt_text or not li_text:
        return gt_text, li_text, dict(stats)
    gt_calls = _gt_inline_calls_in_function(gt_text, pair_func)
    candidates = []
    for name in gt_calls:
        if name not in candidates:
            candidates.append(name)
    stats["gt_tail_inline_candidates"] = len(candidates)
    if not candidates:
        return gt_text, li_text, dict(stats)
    li_call_names = {site["name"]
                     for _idx, site in find_call_sites(li_text.splitlines())}
    cur_gt = gt_text
    for callee in candidates:
        def _skip(reason):
            stats["gt_tail_inline_skipped"] += 1
            stats[f"gt_tail_inline_skipped_{reason}"] += 1

        if callee == pair_func:
            _skip("self_call")
            continue
        if callee.startswith("llvm."):
            _skip("intrinsic")
            continue
        if callee in li_call_names:
            _skip("tgt_still_calls")
            continue
        texts, reason = _gt_inline_resolve_texts(
            callee, gt_defs, gt_def_index, bc_paths, bc_for_name)
        if reason is not None or not texts:
            _skip(reason or "no_gt_definition")
            continue
        if len({_gt_inline_normalized(t) for t in texts}) > 1:
            _skip("multiple_conflicting_definitions")
            continue
        cleaned = _gt_inline_clean_text(texts[0])
        callee_defines = {}
        for dname, dbody in split_functions(cleaned):
            if dname is not None:
                callee_defines[dname] = dbody
        if set(callee_defines.keys()) != {callee}:
            _skip("extracted_defines_mismatch")
            continue
        cbody = callee_defines[callee]
        csig = parse_header(cbody[0]) if cbody else None
        if csig is None:
            _skip("extracted_header_unparseable")
            continue
        if csig["vararg"]:
            _skip("vararg_callee")
            continue
        instrs = _gt_inline_instr_count(cbody[1:-1] if len(cbody) >= 2 else [])
        stats[f"gt_tail_inline_instrs_{callee}"] = instrs
        if instrs > max_instrs:
            _skip("over_budget")
            continue
        body_calls = _gt_inline_calls_in_function(cleaned, callee)
        if callee in body_calls or pair_func in body_calls:
            _skip("recursive_callee")
            continue
        ok, merged, mreason, _info = _gt_inline_merge(cur_gt, callee, texts[0])
        if not ok:
            _skip(mreason or "merge_failed")
            continue
        if not verify_text(merged)[0]:
            _skip("merged_verify_failed")
            continue
        ok_inl, inlined, _msg = inline_named_callee(merged, callee)
        if not ok_inl:
            _skip("inline_failed")
            continue
        inlined_clean, _st = strip_text(inlined)
        if not verify_text(inlined_clean)[0]:
            _skip("inlined_verify_failed")
            continue
        if callee in _gt_inline_calls_in_function(inlined_clean, pair_func):
            _skip("inline_incomplete")
            continue
        cur_gt = inlined_clean
        stats["gt_tail_inline_inlined"] += 1
        stats[f"gt_tail_inline_callee_{callee}"] = 1
    return cur_gt, li_text, dict(stats)

def canonicalize_one_pair(case_data, matched, pair_dir, demanded_info=None,
                          dead_map=None, demanded_param_widths=None, *,
                          relax_ret=True,
                          align_mem_intrinsics=True,
                          project_dead_callee_params=True,
                          gt_bc_paths=None,
                          gt_def_index=None,
                          gt_defs=None,
                          occurrence=0):
    """Canonicalize one matched pair in-memory through all four stages.

    Writes ``gt.ll``, ``lifted_canon.ll``, ``gt_v2.ll``/``lifted_v2.ll``,
    ``gt_v2b.ll``/``lifted_v2b.ll``, ``gt_canonical.ll``/
    ``lifted_canonical.ll`` (the v2c output) and ``pair_meta.json`` into
    ``pair_dir`` and returns the meta dict.  ``status`` is ``READY``,
    ``SKIP_COMPLEX_ABI`` or ``VERIFY_FAIL`` (the last still writes the
    best-effort texts so failures stay inspectable).
    """
    gt_name = matched["gt_name"]
    pd_name = pair_dir_name(gt_name, occurrence)
    os.makedirs(pair_dir, exist_ok=True)
    meta = {
        "gt_name": gt_name,
        "pair_dir_name": pd_name,
        "lifted_name": matched.get("lifted_name"),
        "addr": matched.get("addr"),
        "size": matched.get("size"),
        "cu_file": matched.get("cu_file"),
        "gt_bc_path": matched.get("gt_bc_path"),
        "status": "SKIP_COMPLEX_ABI",
        "skip_reason": None,
        "gt_sig": None,
        "lifted_sig": None,
        "demanded_ret": demanded_info.get("demanded_ret") if demanded_info else None,
        "demanded_width": demanded_info.get("demanded_width") if demanded_info else None,
        "transitive_ret": demanded_info.get("transitive_ret") if demanded_info else None,
        "filtered_unlinked_call_sites":
            demanded_info.get("filtered_unlinked_call_sites") if demanded_info else None,
        "transitive_dead_callers":
            demanded_info.get("transitive_dead_callers") if demanded_info else None,
        "relaxed_ret": None,
        "over_pruned_ret": False,
        "unified_ret": None,
        "canon_level": None,
        "v2_level": None,
        "v2b_level": None,
        "v2c_level": None,
        "v2d_level": None,
        "verify": {"gt": False, "lifted": False},
        "stats": {},
    }

    def _fail(reason):
        meta["skip_reason"] = reason
        _write_text(os.path.join(pair_dir, "pair_meta.json"),
                    json.dumps(meta, indent=2) + "\n")
        return meta

    # --- base stage: GT extraction + lifted canonicalization -----------
    gt_path = os.path.join(pair_dir, "gt.ll")
    ok, msg, cmd = generate_gt_ll(gt_name, matched["gt_bc_path"], gt_path)
    meta["gt_extract_cmd"] = cmd
    if not ok:
        return _fail(f"gt_extract_failed: {msg}")
    with open(gt_path) as fh:
        gt_text = fh.read()
    gt_ok, gt_msg, _ = verify_ir_text(gt_text, "gt")
    meta["verify"]["gt_extract"] = gt_ok
    if not gt_ok:
        return _fail(f"gt_verify_failed: {gt_msg}")
    gt_sig = None
    for line in gt_text.splitlines():
        if line.startswith("define "):
            s = parse_sig_line(line)
            if s and s["name"] == gt_name:
                gt_sig = s
                break
    lifted_info = case_data.lifted_defines.get(matched["lifted_name"])
    if gt_sig is None or lifted_info is None:
        return _fail("signature_parse_failed")
    lifted_sig = lifted_info["sig"]
    meta["gt_sig"] = {"ret": gt_sig["ret"], "param_types": gt_sig["param_types"],
                      "vararg": gt_sig["vararg"], "cc": gt_sig.get("cc")}
    meta["lifted_sig"] = {"ret": lifted_sig["ret"],
                          "param_types": lifted_sig["param_types"],
                          "vararg": lifted_sig["vararg"], "cc": lifted_sig.get("cc")}
    complex_reason = sig_complexity(gt_sig, lifted_sig)
    if complex_reason:
        return _fail(complex_reason)

    chosen_base = None
    for level in ("A", "B", "C", "D"):
        ctx = CanonContext(case_data, gt_name, gt_text, level)
        try:
            canon_text = ctx.build(lifted_sig, lifted_info["body"], gt_sig)
        except Exception as exc:  # noqa: BLE001 - ladder must degrade, not crash
            continue
        ok_c, _msg_c, _ = verify_ir_text(canon_text, f"canon{level}")
        if ok_c:
            chosen_base = (level, ctx, canon_text)
            break
    if chosen_base is None:
        return _fail("verify_failed_all_levels(base)")
    base_level, base_ctx, canon_text = chosen_base
    meta["canon_level"] = base_level
    meta["stats"]["base"] = base_ctx.stats
    # Fold RELRO GOT external-function-pointer loads (e.g. the O0
    # strcmp/rev_strcmp wrappers passing ``&strcmp`` to ``cmp_name``)
    # into direct ``@sym`` references, matching GT's function pointer.
    # C++ NativeFunctionPointerPromotion now folds these natively; this
    # pass is retained only for backwards compatibility with old lifted
    # .ll artifacts.
    folded_text, fold_stats = fold_relro_got_function_loads(
        canon_text, gt_text,
        getattr(case_data, "relro_got_function_slots", {}) or {})
    if fold_stats.get("relro_got_fnptr_folded"):
        if verify_ir_text(folded_text, "canon_relro")[0]:
            canon_text = folded_text
        else:
            fold_stats["relro_got_fnptr_reverted"] = 1
    meta["stats"]["relro_got_fnptr"] = fold_stats
    _write_text(os.path.join(pair_dir, "lifted_canon.ll"), canon_text)

    # --- v2 stage: strip/mem2reg/rodata/relaxed-ret + wrapper inline ---
    never_relax = (not relax_ret) or gt_name == "main" or bool(
        demanded_info and demanded_info.get("exported"))
    demanded_width = demanded_info.get("demanded_width") if demanded_info else None
    unified, relaxed, over = decide_unified(
        gt_sig["ret"], lifted_sig["ret"], demanded_width, never_relax)
    meta["unified_ret"] = unified
    meta["relaxed_ret"] = relaxed
    meta["over_pruned_ret"] = over
    chosen_v2 = None
    gt_v2 = lifted_v2 = ""
    gt_info = lift_info = {}
    for lname, use_mem, use_ro, use_uni in (
            ("L1", True, True, True), ("L2", True, False, True),
            ("L3", False, False, True), ("L4", False, False, False)):
        u = unified if use_uni else gt_sig["ret"]
        gt_v2, gt_info = build_gt_v2(gt_text, gt_name, gt_sig, u, use_mem)
        ctx = None
        if use_ro:
            try:
                ctx = CanonContext(case_data, gt_name, gt_text, "A")
            except Exception:  # noqa: BLE001
                ctx = None
        lifted_v2, lift_info = build_lifted_v2(
            canon_text, gt_name, gt_sig["ret"], u, use_ro, ctx)
        g_ok, _g = verify_text(gt_v2)
        l_ok, _l = verify_text(lifted_v2)
        g_ret, g_params = target_sig_of(gt_v2, gt_name)
        l_ret, l_params = target_sig_of(lifted_v2, gt_name)
        if g_ok and l_ok and g_ret is not None and g_ret == l_ret and g_params == l_params:
            chosen_v2 = (lname, u, gt_v2, lifted_v2)
            break
    meta["stats"]["v2"] = {
        "gt_strip": gt_info.get("strip1", {}),
        "lifted_strip": lift_info.get("strip", {}),
        "rodata": lift_info.get("rodata", {}).get("stats", {}),
        "rodata_bases": lift_info.get("rodata", {}).get("bases", []),
        "mem2reg_ok": bool(gt_info.get("mem2reg_ok")),
        "gt_inline_ok": bool(gt_info.get("gt_inline_ok", True)),
        "inline_ok": bool(lift_info.get("inline_ok")),
    }
    if chosen_v2 is None:
        meta["status"] = "VERIFY_FAIL"
        meta["v2_level"] = "L4_FAIL"
        meta["skip_reason"] = "v2_verify_failed_all_levels"
        _write_text(os.path.join(pair_dir, "gt_v2.ll"), gt_v2)
        _write_text(os.path.join(pair_dir, "lifted_v2.ll"), lifted_v2)
        _write_text(os.path.join(pair_dir, "gt_canonical.ll"), gt_v2)
        _write_text(os.path.join(pair_dir, "lifted_canonical.ll"), lifted_v2)
        return _fail(meta["skip_reason"])
    meta["v2_level"], _u, gt0, li0 = chosen_v2
    if meta["v2_level"] == "L4" and _u != unified:
        meta["relaxed_ret"] = None
        meta["over_pruned_ret"] = False
    _write_text(os.path.join(pair_dir, "gt_v2.ll"), gt0)
    _write_text(os.path.join(pair_dir, "lifted_v2.ll"), li0)

    # --- v2b stage: dead-param projection, call-void align, ptr lift ---
    if project_dead_callee_params:
        gt2, li2, s2 = apply_fix2(gt0, li0, gt_name, dead_map or {},
                                  demanded_param_widths=demanded_param_widths)
    else:
        gt2, li2, s2 = gt0, li0, {}
    li3, s1 = apply_fix1(li2, gt2)
    li4, s3 = apply_ptr_lift(li3)
    agg_b = {"fix2": s2, "fix1": s1, "fix3": s3}
    ok_opt, li4o, opt_err = opt_pass(li4, "instcombine,dce", suffix="lift")
    agg_b["fix3"]["opt_instcombine_ok"] = 1 if ok_opt else 0
    if not ok_opt:
        agg_b["fix3"]["opt_error"] = (opt_err or "")[:200]
    candidates_b = [
        ("L3_full_opt", gt2, li4o if ok_opt else li4),
        ("L2_full_noopt", gt2, li4),
        ("L1_fix1_fix2", gt2, li3),
        ("L0_v2_copy", gt0, li0),
    ]
    gt_verify_b = {}
    for tag, gtext in (("gt2", gt2), ("gt0", gt0)):
        gt_verify_b[tag] = verify_text(gtext)[0]
    chosen_b = None
    for level, gtext, ltext in candidates_b:
        gtag = "gt0" if level == "L0_v2_copy" else "gt2"
        if not gt_verify_b[gtag]:
            continue
        if verify_text(ltext)[0]:
            chosen_b = (level, gtext, ltext)
            break
    meta["stats"]["v2b"] = agg_b
    if chosen_b is None:
        meta["status"] = "VERIFY_FAIL"
        meta["v2b_level"] = "VERIFY_FAIL"
        meta["skip_reason"] = "v2b_verify_failed_all_levels"
        _write_text(os.path.join(pair_dir, "gt_v2b.ll"), gt0)
        _write_text(os.path.join(pair_dir, "lifted_v2b.ll"), li0)
        _write_text(os.path.join(pair_dir, "gt_canonical.ll"), gt0)
        _write_text(os.path.join(pair_dir, "lifted_canonical.ll"), li0)
        return _fail(meta["skip_reason"])
    meta["v2b_level"], gt1, li1 = chosen_b
    _write_text(os.path.join(pair_dir, "gt_v2b.ll"), gt1)
    _write_text(os.path.join(pair_dir, "lifted_v2b.ll"), li1)

    # Symmetric pre-v2c fold of strictly read-only ``constant ptr @fn``
    # global loads into direct ``@fn`` calls on BOTH sides (e.g.
    # ``@secure_zero_memory.memset_v = hidden constant ptr @memset``
    # loaded then called indirectly in GT).  Each side is guarded by
    # ``opt -passes=verify`` and falls back independently on failure.
    const_fold_stats = {}
    for side, side_text in (("gt", gt1), ("lifted", li1)):
        folded_side, side_stats = fold_constant_fnptr_global_loads(side_text)
        if side_stats.get("const_fnptr_loads_folded"):
            if verify_text(folded_side)[0]:
                if side == "gt":
                    gt1 = folded_side
                else:
                    li1 = folded_side
            else:
                side_stats["const_fnptr_reverted"] = 1
        const_fold_stats[side] = side_stats
    meta["stats"]["const_fnptr_global"] = const_fold_stats

    # --- v2c stage: llvm.mem* intrinsic alignment ----------------------
    if not align_mem_intrinsics:
        meta["v2c_level"] = "skipped"
        meta["stats"]["v2c"] = {}
        gt_final, li_final = gt1, li1
    else:
        gt_libc, gt_intr = called_families(gt1)
        li_libc, li_intr = called_families(li1)
        li_families = li_libc & gt_intr
        gt_families = gt_libc & li_intr
        gt2c, s_gt = convert_side(gt1, gt_families) if gt_families else (gt1, {})
        li2c, s_li = convert_side(li1, li_families) if li_families else (li1, {})
        stats_c = {"gt": s_gt, "lifted": s_li,
                   "li_families": sorted(li_families),
                   "gt_families": sorted(gt_families)}
        stats_c["sites_converted"] = (
            sum(v for k, v in s_gt.items() if k.startswith("sites_"))
            + sum(v for k, v in s_li.items() if k.startswith("sites_")))
        meta["stats"]["v2c"] = stats_c
        gt_opt, li_opt = gt2c, li2c
        if gt_families:
            ok_o, txt_o, _e = opt_pass(gt2c, "instcombine,dce", suffix="gtc")
            if ok_o:
                gt_opt = txt_o
        if li_families:
            ok_o, txt_o, _e = opt_pass(li2c, "instcombine,dce", suffix="lic")
            if ok_o:
                li_opt = txt_o
        gt_verify_c = {"gt2": verify_text(gt_opt)[0], "gt0": verify_text(gt1)[0]}
        chosen_c = None
        for level, gtext, ltext in (
                ("L2_full_opt", gt_opt, li_opt),
                ("L1_full_noopt", gt2c, li2c),
                ("L0_v2b_copy", gt1, li1)):
            gtag = "gt0" if level == "L0_v2b_copy" else "gt2"
            if not gt_verify_c[gtag]:
                continue
            if verify_text(ltext)[0]:
                chosen_c = (level, gtext, ltext)
                break
        if chosen_c is None:
            meta["status"] = "VERIFY_FAIL"
            meta["v2c_level"] = "VERIFY_FAIL"
            meta["skip_reason"] = "v2c_verify_failed_all_levels"
            _write_text(os.path.join(pair_dir, "gt_canonical.ll"), gt1)
            _write_text(os.path.join(pair_dir, "lifted_canonical.ll"), li1)
            return _fail(meta["skip_reason"])
        meta["v2c_level"], gt_final, li_final = chosen_c

    # --- v2d stage: non-escaping stack-slot split + noreturn sync --
    v2d_stats = {}
    li_split, split_stats = split_nonescaping_stack_slots(
        li_final, gt_name, gt_final)
    v2d_stats["stack_split"] = split_stats
    stack_applied = False
    if split_stats.get("slots_split") and verify_text(li_split)[0]:
        li_final = li_split
        stack_applied = True
    try:
        nr_names = [n for n in base_ctx.noreturn_callees_in_pair()
                    if n != gt_name]
    except Exception:
        nr_names = []
    gt_nr, li_nr, nr_stats = sync_noreturn_declares(
        gt_final, li_final, nr_names, gt_name)
    v2d_stats["noreturn"] = nr_stats
    nr_applied = False
    if nr_stats.get("noreturn_synced") and verify_text(gt_nr)[0] \
            and verify_text(li_nr)[0]:
        gt_final, li_final = gt_nr, li_nr
        nr_applied = True
    meta["stats"]["v2d"] = v2d_stats
    if stack_applied and nr_applied:
        meta["v2d_level"] = "stack_split+noreturn"
    elif stack_applied:
        meta["v2d_level"] = "stack_split"
    elif nr_applied:
        meta["v2d_level"] = "noreturn"
    else:
        meta["v2d_level"] = "none"

    # --- v2e stage: bounded same-module GT callee inlining --------------
    # When the lifted body already merged a tail-call target (so tgt no
    # longer calls @callee) but the GT body still calls its opaque
    # declaration, inline GT's own bounded definition into the GT (src)
    # module at depth 1.  apply_gt_tail_inline verifies every candidate
    # and falls back per candidate; the result is re-verified here
    # before it may replace gt_final.
    gt_tail_stats = {}
    gt_tail_applied = False
    try:
        gt_e, _li_e, gt_tail_stats = apply_gt_tail_inline(
            gt_final, li_final, gt_name,
            bc_paths=gt_bc_paths, gt_def_index=gt_def_index,
            gt_defs=gt_defs, bc_for_name=base_ctx.bc_for_gt_name)
    except Exception as exc:  # noqa: BLE001 - stage must degrade, not crash
        gt_tail_stats = {"gt_tail_inline_error": repr(exc)[:200]}
        gt_e = gt_final
    if gt_tail_stats.get("gt_tail_inline_inlined") \
            and verify_text(gt_e)[0] and verify_text(li_final)[0]:
        gt_final = gt_e
        gt_tail_applied = True
    meta["stats"]["v2e"] = gt_tail_stats
    meta["v2e_level"] = "gt_tail_inline" if gt_tail_applied else "none"

    _write_text(os.path.join(pair_dir, "gt_canonical.ll"), gt_final)
    _write_text(os.path.join(pair_dir, "lifted_canonical.ll"), li_final)
    g_ok, _ = verify_text(gt_final)
    l_ok, _ = verify_text(li_final)
    meta["verify"] = {"gt": bool(g_ok), "lifted": bool(l_ok)}
    if g_ok and l_ok:
        meta["status"] = "READY"
        meta["skip_reason"] = None
    else:
        meta["status"] = "VERIFY_FAIL"
        meta["skip_reason"] = "final_verify_failed"
    _write_text(os.path.join(pair_dir, "pair_meta.json"),
                json.dumps(meta, indent=2) + "\n")
    return meta


def canonicalize_case(case_data, alignment, pairs_root, demanded_map=None,
                      dead_map=None, demanded_param_widths=None, *,
                      relax_ret=True,
                      align_mem_intrinsics=True,
                      project_dead_callee_params=True,
                      gt_bc_paths=None,
                      gt_def_index=None,
                      gt_defs=None):
    """Canonicalize every ``matched`` entry (alignment order)."""
    # Build the GT definition index once per case when bitcode paths
    # were threaded through and the caller did not supply an index.
    if gt_def_index is None and gt_defs is None and gt_bc_paths:
        gt_def_index = build_gt_definition_index(gt_bc_paths, workers=8)
    metas = []
    seen_gt = {}
    for matched in alignment.get("matched", []):
        occurrence = seen_gt.get(matched["gt_name"], 0)
        seen_gt[matched["gt_name"]] = occurrence + 1
        pair_dir = os.path.join(pairs_root, pair_dir_name(matched["gt_name"], occurrence))
        dinfo = (demanded_map or {}).get(matched["gt_name"])
        meta = canonicalize_one_pair(
            case_data, matched, pair_dir, demanded_info=dinfo,
            dead_map=dead_map or {},
            demanded_param_widths=demanded_param_widths,
            relax_ret=relax_ret,
            align_mem_intrinsics=align_mem_intrinsics,
            project_dead_callee_params=project_dead_callee_params,
            gt_bc_paths=gt_bc_paths,
            gt_def_index=gt_def_index,
            gt_defs=gt_defs,
            occurrence=occurrence)
        meta["pair_dir"] = pair_dir
        metas.append(meta)
    return metas


def clear_caches():
    """Drop all sem_equiv module-level caches (primarily for tests)."""
    _VERIFY_CACHE.clear()
    _TEXT_MASK_CACHE.clear()
    _TEXT_ATTR_GROUPS_CACHE.clear()
    _TEXT_EXPLICIT_NORETURN_CACHE.clear()
    _TEXT_INFER_NORETURN_CACHE.clear()
    _BC_NORM_CACHE.clear()
    _BC_NORETURN_CACHE.clear()
    _GT_CALLEE_TEXT_CACHE.clear()
    _detect_gt_noreturn_cached.cache_clear()
    try:
        align_mod.clear_bc_caches()
    except Exception:
        pass


clear_sem_equiv_caches = clear_caches
_clear_caches = clear_caches
