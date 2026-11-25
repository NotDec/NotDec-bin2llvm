#!/usr/bin/env python3

"""Trace the source of residual register reads in NotDec native IR.

This is the prototype used to design `NativeRegisterReadAudit` (the cleanup
stage diagnostic described in
`logs/20261126-01-native-read-source-audit-plan.md`).  It answers, for every
register read left in the final `.ll`:

  * what the value is consumed by (first hop),
  * which function / call site demands it (cross-function chain), and
  * whether any real sink observes it at all (`dead`/`cycle` only -> the read
    has no source and should not survive cleanup).

Definitions (same as the plan log):

  真 sink            value is finally consumed and stops being register passing:
                     external call argument, internal vararg argument, indirect
                     call argument, memory store, control flow, load address.
  透传帧             a function on the chain that has no local access to the
                     register and only forwards the value.
  无观察者 (unobserved)
                     every path from the read ends in a dead value or a value
                     cycle; no真 sink is reachable.

Usage:

  scripts/native-register-read-provenance.py out.ll
  scripts/native-register-read-provenance.py out.ll --unit R9 --examples 3
  scripts/native-register-read-provenance.py out.ll --trace FUN_2a9cf0:%R9.return_read
"""

from __future__ import annotations

import argparse
import collections
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterable

MD_DEF = re.compile(r'^!(\d+) = !\{(.*)\}\s*$')
RANGE_NODE = re.compile(r'^i32 (\d+), i32 (\d+), !"([^"]*)", i32 (\d+), i32 (\d+)$')
FIELD_RE = re.compile(r'!"([^"=]*)=([^"]*)"')
REG_LOAD = re.compile(r'^load i(\d+), ptr @([-\w.$]+)')
REG_PARTIAL = re.compile(
    r'^call i(\d+) @notdec\.partial_read\.i(\d+)\.i(\d+)'
    r'\(ptr (?:nonnull )?@([-\w.$]+), i64 (\d+)\)')
REG_CLOBBER = re.compile(
    r'^call i(\d+) @notdec\.register\.summary_clobber\.i(\d+)\(\)')
SDEF = re.compile(r'^(%[-\w.$]+)\s*=\s*(.*)$')
FUNC_DEF = re.compile(r'^define\s+(.*?)@([-\w.$]+)\((.*?)\)(.*)\{\s*$')
FUNC_DECL = re.compile(r'^declare\s+(.*?)@([-\w.$]+)\((.*?)\)(.*)$')
VALUE_REF = re.compile(r'%[-\w.$]+')
SYMBOL_REF = re.compile(r'@[-\w.$]+')
BRANCH_OPS = {'br', 'switch', 'indirectbr', 'resume', 'unreachable'}
# Roots that mean "observed".  `intrinsic_arg` is included because notdec/llvm
# intrinsics are opaque consumers for this audit; they are reported separately.
SINK_CATEGORIES = {
    'external_arg', 'vararg_boundary', 'indirect_arg', 'abi_return',
    'store_value', 'store_addr', 'control', 'load_value', 'intrinsic_arg',
    'frame_escape', 'register_write', 'clobber_placeholder_arg',
}
NO_OBSERVER_CATEGORIES = {'dead', 'cycle', 'dead_param'}


# --------------------------------------------------------------------------
# text parsing helpers
# --------------------------------------------------------------------------

def split_top(text: str, sep: str = ',') -> list[str]:
    out: list[str] = []
    depth = 0
    quoted = False
    cur: list[str] = []
    for ch in text:
        if quoted:
            cur.append(ch)
            if ch == '"':
                quoted = False
            continue
        if ch == '"':
            quoted = True
            cur.append(ch)
            continue
        if ch in '({[<':
            depth += 1
        elif ch in ')}]>':
            depth -= 1
        if ch == sep and depth == 0:
            out.append(''.join(cur))
            cur = []
        else:
            cur.append(ch)
    if cur:
        out.append(''.join(cur))
    return out


def parse_insertvalue(body: str):
    if not body.startswith('insertvalue '):
        return None
    text = body[len('insertvalue '):]
    m = re.search(r',\s*(\d+)\s*$', text)
    if not m:
        return None
    index = int(m.group(1))
    text = text[:m.start()]
    parts = split_top(text)
    if len(parts) < 2:
        return None
    aggregate = parts[0].strip().split()[-1]
    value = ','.join(parts[1:]).strip().split()[-1]
    return aggregate, value, index


def parse_extractvalue(body: str):
    if not body.startswith('extractvalue '):
        return None
    text = body[len('extractvalue '):]
    m = re.search(r',\s*(\d+)\s*$', text)
    if not m:
        return None
    index = int(m.group(1))
    text = text[:m.start()]
    parts = split_top(text)
    if not parts:
        return None
    return parts[-1].strip().split()[-1], index


@dataclass
class Function:
    name: str
    prefix: str
    params: list[tuple[str, str | None]]
    line: int
    declaration: bool = False
    metadata: dict[str, int] = field(default_factory=dict)
    blocks: list[str] = field(default_factory=list)
    instructions: list[tuple[str, str, int]] = field(default_factory=list)
    defs: dict[str, int] = field(default_factory=dict)
    uses: dict[str, list[int]] = field(
        default_factory=lambda: collections.defaultdict(list))
    calls: dict[int, dict] = field(default_factory=dict)
    globally_used: set[str] = field(default_factory=set)


def parse_params(text: str) -> list[tuple[str, str | None]]:
    params: list[tuple[str, str | None]] = []
    for raw in split_top(text):
        raw = raw.strip()
        if not raw:
            continue
        m = re.match(r'^(.*?)(?:\s+(%[-\w.$]+))$', raw)
        params.append((m.group(1).strip(), m.group(2)) if m
                      else (raw, None))
    return params


class Module:
    def __init__(self, path: Path):
        self.metadata: dict[int, str] = {}
        self.functions: dict[str, Function] = {}
        self.order: list[str] = []
        self.registers: dict[str, int] = {}
        self.unparsed_calls = 0
        self._parse(path)
        self.exported = {
            name for name, func in self.functions.items()
            if not func.declaration
            and not re.search(r'\b(internal|private)\b', func.prefix)
        }
        self.callers: dict[str, list[tuple[str, int]]] = \
            collections.defaultdict(list)
        for name in self.order:
            func = self.functions[name]
            if func.declaration:
                continue
            for index, call in func.calls.items():
                if call['callee'] is not None:
                    self.callers[call['callee']].append((name, index))

    # -- parsing ----------------------------------------------------------
    def _parse(self, path: Path) -> None:
        current: Function | None = None
        block: str | None = None
        with path.open(encoding='utf-8', errors='replace') as handle:
            for line_number, raw in enumerate(handle, 1):
                line = raw.rstrip('\n')
                if line.startswith('!'):
                    m = MD_DEF.match(line)
                    if m:
                        self.metadata[int(m.group(1))] = m.group(2)
                    continue
                if line.startswith('@'):
                    m = re.match(
                        r'^(@[-\w.$]+)\s*=.*!notdec\.register\s+!(\d+)', line)
                    if m:
                        self.registers[m.group(1)] = int(m.group(2))
                    continue
                if line.startswith('define '):
                    m = FUNC_DEF.match(line)
                    if not m:
                        current = None
                        continue
                    prefix, name, params, suffix = m.groups()
                    current = Function(name, prefix.strip(),
                                       parse_params(params), line_number)
                    self._read_function_metadata(current, suffix)
                    self.functions[name] = current
                    self.order.append(name)
                    block = None
                    continue
                if line.startswith('declare '):
                    m = FUNC_DECL.match(line)
                    if m:
                        prefix, name, params, suffix = m.groups()
                        func = Function(name, prefix.strip(),
                                        parse_params(params), line_number,
                                        declaration=True)
                        self._read_function_metadata(func, suffix)
                        self.functions[name] = func
                        current = None
                    continue
                if current is None:
                    continue
                stripped = line.strip()
                if stripped == '}':
                    current = None
                    block = None
                    continue
                if not stripped:
                    continue
                if stripped.endswith(':') or re.match(
                        r'^[-\w.$]+:\s*(;.*)?$', stripped):
                    block = stripped.split(':')[0]
                    current.blocks.append(block)
                    continue
                if stripped.startswith(';'):
                    continue
                self._parse_instruction(current, block, stripped, line_number)

    @staticmethod
    def _read_function_metadata(func: Function, suffix: str) -> None:
        for key in ('params', 'returns', 'summary', 'abi'):
            m = re.search(r'!notdec\.register\.' + key + r'\s+!(\d+)', suffix)
            if m:
                func.metadata[key] = int(m.group(1))

    def _parse_instruction(self, func: Function, block: str | None,
                           text: str, line_number: int) -> None:
        index = len(func.instructions)
        func.instructions.append((block or '', text, line_number))
        m = SDEF.match(text)
        if m:
            func.defs[m.group(1)] = index
            body = m.group(2)
        else:
            body = text
        for value in VALUE_REF.findall(body):
            func.uses[value].append(index)
        for symbol in SYMBOL_REF.findall(body):
            func.globally_used.add(symbol)
        if not re.search(r'\b(call|invoke)\b', body):
            return
        tail = body[re.search(r'\b(call|invoke)\b', body).start():]
        call = self._parse_call(tail)
        if call is None:
            self.unparsed_calls += 1
            return
        func.calls[index] = call

    @staticmethod
    def _parse_call(tail: str) -> dict | None:
        for m in re.finditer(r'@([-\w.$]+)\(', tail):
            start = m.end() - 1
            depth = 0
            end = None
            for pos in range(start, len(tail)):
                if tail[pos] == '(':
                    depth += 1
                elif tail[pos] == ')':
                    depth -= 1
                    if depth == 0:
                        end = pos
                        break
            if end is None:
                continue
            after = tail[end + 1:].strip()
            if after == '' or after.startswith('#'):
                args = [arg for arg in split_top(tail[m.end():end]) if arg]
                return {'callee': m.group(1), 'indirect': None,
                        'args': [arg.strip() for arg in args]}
        m = re.match(
            r'^(?:call|invoke)\s+(?:\S+\s+)*?(%[-\w.$]+)\((.*)\)\s*$', tail)
        if m:
            args = [arg for arg in split_top(m.group(2)) if arg]
            return {'callee': None, 'indirect': m.group(1),
                    'args': [arg.strip() for arg in args]}
        return None

    # -- metadata ---------------------------------------------------------
    def range_slots(self, node_id: int | None, depth: int = 0):
        raw = self.metadata.get(node_id) if node_id else None
        if raw is None or depth > 8:
            return []
        m = RANGE_NODE.match(raw.strip())
        if m:
            index, _space, name, offset, width = m.groups()
            return [(int(index), name, int(offset), int(width))]
        slots = []
        for part in split_top(raw):
            part = part.strip()
            if not part:
                continue
            ref = re.match(r'^!(\d+)$', part)
            if ref:
                slots.extend(self.range_slots(int(ref.group(1)), depth + 1))
                continue
            m = RANGE_NODE.match(part)
            if m:
                index, _space, name, offset, width = m.groups()
                slots.append((int(index), name, int(offset), int(width)))
        return slots

    def fields(self, node_id: int | None, depth: int = 0) -> dict[str, str]:
        raw = self.metadata.get(node_id) if node_id else None
        if raw is None or depth > 4:
            return {}
        if 'name=' in raw:
            result = {}
            for part in split_top(raw):
                m = FIELD_RE.search(part)
                if m:
                    result[m.group(1)] = m.group(2)
            return result
        result: dict[str, str] = {}
        for part in split_top(raw):
            ref = re.match(r'^!(\d+)$', part.strip())
            if ref:
                result.update(self.fields(int(ref.group(1)), depth + 1))
        return result

    def unit_name(self, symbol: str | None) -> str:
        if not symbol:
            return ''
        return symbol.lstrip('@')


# --------------------------------------------------------------------------
# provenance walk
# --------------------------------------------------------------------------

class Tracer:
    def __init__(self, module: Module):
        self.module = module
        self.functions = module.functions
        self.memo: dict[tuple, dict] = {}

    def _instr(self, function: str, index: int):
        return self.functions[function].instructions[index]

    def roots(self, node: tuple, stack: set | None = None,
              budget: list | None = None, cut: list | None = None) -> dict:
        """Reachable roots from (function, value, field).

        Returns ``category -> (sink description, witness path)``.  ``field``
        is None for scalars / whole aggregates or an index while tracking one
        field of a returned struct.
        """
        if budget is None:
            budget = [200000]
        if stack is None:
            stack = set()
        if node in self.memo:
            return self.memo[node]
        if node in stack:
            if cut is not None:
                cut[0] = True
            return {'cycle': (self.describe(node), [])}
        if budget[0] <= 0:
            return {'budget': ('', [])}
        budget[0] -= 1
        stack.add(node)
        function, value, field = node
        func = self.functions.get(function)
        out: dict[str, tuple] = collections.OrderedDict()
        if func is None:
            stack.discard(node)
            return {'unknown_fn': (function, [])}
        cut_local = [False]
        for index in func.uses.get(value, []):
            block, text, _line = func.instructions[index]
            sub = self._classify(function, value, field, index, text,
                                 stack, budget, cut_local)
            for category, (detail, path) in sub.items():
                if category not in out:
                    out[category] = (detail, path)
        if not out:
            if value in [name for _type, name in func.params]:
                out['dead_param'] = (function, [])
            elif value in func.defs:
                out['dead'] = ('%s line %d' % (
                    function, func.instructions[func.defs[value]][2]), [])
            else:
                out['dead'] = ('%s line ?' % function, [])
        stack.discard(node)
        cut_flag = (cut[0] if cut is not None else False) or cut_local[0]
        if not cut_flag and budget[0] > 0:
            self.memo[node] = out
        return out

    @staticmethod
    def describe(node: tuple) -> str:
        function, value, field = node
        return '%s:%s%s' % (function, value,
                            '' if field is None else '#%d' % field)

    def _classify(self, function: str, value: str, field, index: int,
                  text: str, stack: set, budget: list,
                  cut: list) -> dict:
        out: dict[str, tuple] = collections.OrderedDict()
        func = self.functions[function]
        m = SDEF.match(text)
        defname = m.group(1) if m else None
        body = m.group(2) if m else text
        opcode = (re.match(r'^(%\S+\s*=\s*)?([a-z]+)', body) or [None, None, ''])[2]
        call = func.calls.get(index)
        line = func.instructions[index][2]

        if call is not None:
            positions = [
                pos for pos, arg in enumerate(call['args'])
                if re.search(r'(?<![\w.$])' + re.escape(value) + r'(?![\w.$])',
                             arg)]
            if not positions:
                return out
            if call['indirect'] is not None:
                out['indirect_arg'] = (
                    '%s@%s:%d' % (call['indirect'], function, line),
                    ['arg -> indirect %s' % call['indirect']])
                return out
            callee = self.functions.get(call['callee'])
            if callee is None:
                return out
            if callee.declaration:
                name = call['callee']
                hop = ['arg -> %s@%s:%d' % (name, function, line)]
                if name.startswith('notdec.register.native_frame.keep'):
                    out['frame_escape'] = (name, hop)
                elif name.startswith('notdec.partial_write') or \
                        name.startswith('notdec.reg.write'):
                    out['register_write'] = (name, hop)
                elif name.startswith('notdec.register.summary_clobber'):
                    out['clobber_placeholder_arg'] = (name, hop)
                elif name.startswith('llvm.') or name.startswith('notdec.'):
                    out['intrinsic_arg'] = (name, hop)
                else:
                    out['external_arg'] = (name, hop)
                return out
            fixed = 0
            for type_text, _name in callee.params:
                if type_text.strip() == '...':
                    break
                fixed += 1
            for position in positions:
                if position >= fixed:
                    out['vararg_boundary'] = (
                        '%s@%s:%d' % (callee.name, function, line),
                        ['arg -> %s vararg#%d' % (callee.name, position)])
                    continue
                param = callee.params[position][1]
                if param is None:
                    out['unnamed_param'] = (callee.name, [])
                    continue
                sub = self.roots((callee.name, param, None), stack, budget, cut)
                for category, (detail, path) in sub.items():
                    if category not in out:
                        out[category] = (
                            detail,
                            ['arg#%d -> %s(%s)' % (position, callee.name, param)]
                            + path)
            return out

        if opcode == 'ret':
            if value not in VALUE_REF.findall(body):
                return out
            if function in self.module.exported:
                out['abi_return'] = ('%s@%d' % (function, line), ['ret (ABI)'])
                return out
            sites = self.module.callers.get(function, [])
            if not sites:
                out['no_direct_caller'] = (
                    function, ['ret -> no direct caller'])
            for caller, call_index in sites:
                info = self.functions[caller].calls[call_index]
                if info['indirect'] is not None:
                    out['indirect_arg'] = (caller, ['ret -> indirect call'])
                    continue
                result = None
                m2 = SDEF.match(self._instr(caller, call_index)[1])
                if m2:
                    result = m2.group(1)
                if result is None:
                    out.setdefault('dead_return', (caller, []))
                    continue
                sub = self.roots((caller, result, field), stack, budget, cut)
                for category, (detail, path) in sub.items():
                    if category not in out:
                        out[category] = (
                            detail, ['ret -> %s.%s' % (caller, result)] + path)
            return out

        if opcode == 'store':
            m2 = re.match(r'^store\s+(.+?),\s*ptr\s+(.+?)(?:,|$)', body)
            if m2:
                stored, address = m2.group(1), m2.group(2)
                site = '%s@%d' % (function, line)
                if re.search(r'(?<![\w.$])' + re.escape(value) + r'(?![\w.$])',
                             address):
                    out['store_addr'] = (site, ['store address'])
                if re.search(r'(?<![\w.$])' + re.escape(value) + r'(?![\w.$])',
                             stored):
                    out['store_value'] = (site, ['store value'])
            return out

        if opcode == 'load':
            m2 = re.match(r'^load\s+.+?,\s*ptr\s+(.+?)(?:,|$)', body)
            if m2 and re.search(
                    r'(?<![\w.$])' + re.escape(value) + r'(?![\w.$])',
                    m2.group(1)):
                if defname:
                    out['load_value'] = ('%s@%d' % (function, line),
                                         ['load address'])
            return out

        if opcode in BRANCH_OPS:
            out['control'] = ('%s@%d' % (function, line), ['control'])
            return out

        if opcode == 'extractvalue':
            parsed = parse_extractvalue(body)
            if parsed:
                aggregate, index2 = parsed
                if value == aggregate:
                    if field is None and defname:
                        sub = self.roots((function, defname, index2),
                                         stack, budget, cut)
                        out.update({k: v for k, v in sub.items()
                                    if k not in out})
                    elif field == index2 and defname:
                        sub = self.roots((function, defname, None),
                                         stack, budget, cut)
                        out.update({k: v for k, v in sub.items()
                                    if k not in out})
            return out

        if opcode == 'insertvalue':
            parsed = parse_insertvalue(body)
            if parsed:
                aggregate, inserted, index2 = parsed
                if value == inserted and defname:
                    sub = self.roots((function, defname, index2), stack,
                                     budget, cut)
                    out.update({k: v for k, v in sub.items() if k not in out})
                elif value == aggregate and defname:
                    sub = self.roots((function, defname, field), stack,
                                     budget, cut)
                    out.update({k: v for k, v in sub.items() if k not in out})
            elif defname:
                sub = self.roots((function, defname, field), stack, budget, cut)
                out.update({k: v for k, v in sub.items() if k not in out})
            return out

        # Pure data movement / arithmetic: keep following the result.
        if defname:
            sub = self.roots((function, defname, field), stack, budget, cut)
            out.update({k: v for k, v in sub.items() if k not in out})
        else:
            out['unhandled'] = (text[:80], [])
        return out


# --------------------------------------------------------------------------
# report
# --------------------------------------------------------------------------

@dataclass
class RegisterRead:
    function: str
    index: int
    block: str
    line: int
    value: str
    unit: str
    offset: int
    width: int
    kind: str
    text: str


def enumerate_reads(module: Module) -> list[RegisterRead]:
    reads: list[RegisterRead] = []
    for name in module.order:
        func = module.functions[name]
        if func.declaration:
            continue
        for index, (block, text, line) in enumerate(func.instructions):
            m = SDEF.match(text)
            if not m:
                continue
            value, body = m.group(1), m.group(2)
            m2 = REG_LOAD.match(body)
            if m2 and '@' + m2.group(2) in module.registers:
                reads.append(RegisterRead(
                    name, index, block, line, value, m2.group(2), 0,
                    int(m2.group(1)), 'entry', text))
                continue
            m2 = REG_PARTIAL.match(body)
            if m2 and '@' + m2.group(4) in module.registers:
                reads.append(RegisterRead(
                    name, index, block, line, value, m2.group(4),
                    int(m2.group(5)), int(m2.group(3)), 'range_entry', text))
                continue
            m2 = REG_CLOBBER.match(body)
            if m2:
                unit = '?'
                ref = re.search(
                    r'!notdec\.register\.summary_ssa\.call_value !(\d+)', text)
                if ref:
                    unit = module.fields(int(ref.group(1))).get('name', '?')
                reads.append(RegisterRead(
                    name, index, block, line, value, unit, 0,
                    int(m2.group(2)), 'placeholder', text))
    for read in reads:
        text = read.text
        if 'summary_ssa.entry' in text:
            read.kind = 'entry'
        elif 'summary_ssa.range_entry' in text:
            read.kind = 'range_entry'
        elif 'call_effect_read' in text:
            reason = ''
            ref = re.search(
                r'!notdec\.register\.summary_ssa\.call_effect_read !(\d+)', text)
            if ref:
                reason = module.fields(int(ref.group(1))).get('reason', '')
            read.kind = 'post_call' + (':' + reason if reason else '')
        elif 'call_value' in text:
            read.kind = 'placeholder'
    return reads


def first_hops(tracer: Tracer, read: RegisterRead) -> list[str]:
    """Immediate uses after skipping pure data movement."""
    hops: list[str] = []
    seen: set[tuple[str, int]] = set()
    work = [(read.value, 0)]
    while work:
        value, depth = work.pop()
        if (value, depth) in seen or depth > 6:
            continue
        seen.add((value, depth))
        func = tracer.functions[read.function]
        for index in func.uses.get(value, []):
            text = func.instructions[index][1]
            m = SDEF.match(text)
            defname = m.group(1) if m else None
            body = m.group(2) if m else text
            call = func.calls.get(index)
            if call is not None:
                positions = [
                    pos for pos, arg in enumerate(call['args'])
                    if re.search(r'(?<![\w.$])' + re.escape(value) +
                                 r'(?![\w.$])', arg)]
                if positions:
                    target = call['callee'] or call['indirect'] or '?'
                    hops.append('arg:%s#%d' % (target, positions[0]))
                continue
            opcode = body.split()[0] if body.split() else ''
            if opcode == 'ret':
                hops.append('ret')
            elif opcode == 'store':
                hops.append('store')
            elif opcode in BRANCH_OPS:
                hops.append('control')
            elif opcode == 'load':
                hops.append('load_addr')
            elif defname is not None:
                work.append((defname, depth + 1))
            else:
                hops.append('?' + opcode)
    return hops


def collapse(path: Iterable[str]) -> str:
    """Render a witness path, collapsing consecutive pass-through hops."""
    out: list[str] = []
    for hop in path:
        if hop.startswith('arg#') or hop.startswith('arg ->'):
            out.append(hop)
        elif hop.startswith('ret'):
            out.append(hop)
        elif hop:
            out.append(hop)
    return ' -> '.join(out) if out else '(immediate)'


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('ir', type=Path)
    parser.add_argument('--unit', help='only this register (e.g. R9)')
    parser.add_argument('--function', help='only reads in this function')
    parser.add_argument('--examples', type=int, default=0,
                        help='print N example chains per group')
    parser.add_argument('--top', type=int, default=12,
                        help='top N rows in aggregate tables')
    parser.add_argument('--trace', help='function:value[,field] to trace')
    args = parser.parse_args()

    module = Module(args.ir)
    tracer = Tracer(module)
    reads = enumerate_reads(module)
    if args.unit:
        reads = [read for read in reads if read.unit == args.unit]
    if args.function:
        reads = [read for read in reads if read.function == args.function]

    if args.trace:
        function, _, rest = args.trace.partition(':')
        value, _, field_text = rest.partition(',')
        field = int(field_text) if field_text else None
        roots = tracer.roots((function, value, field))
        print('%s field=%s' % (tracer.describe((function, value, field)), field))
        for category, (detail, path) in roots.items():
            print('  [%s] %s' % (category, detail))
            print('    ' + collapse(path))
        return 0

    total = len(reads)
    by_kind = collections.Counter(read.kind.split(':')[0] for read in reads)
    print('== register reads (%d) ==' % total)
    print('  entry=%d range_entry=%d post_call=%d placeholder=%d' % (
        by_kind['entry'], by_kind['range_entry'], by_kind['post_call'],
        by_kind['placeholder']))

    rows: dict[str, collections.Counter] = collections.defaultdict(
        collections.Counter)
    root_histogram: collections.Counter = collections.Counter()
    stayed: list[tuple[RegisterRead, dict]] = []
    unobserved: list[tuple[RegisterRead, dict]] = []
    top_sinks: collections.Counter = collections.Counter()
    for read in reads:
        roots = tracer.roots((read.function, read.value, None))
        read_roots = {category: detail for category, (detail, _path)
                      in roots.items()}
        root_set = set(roots)
        row = rows[read.unit]
        row['reads'] += 1
        row[read.kind.split(':')[0]] += 1
        for category in root_set:
            root_histogram[category] += 1
        sinks = root_set & SINK_CATEGORIES
        if 'vararg_boundary' in root_set and sinks <= {'vararg_boundary'}:
            row['vararg_only'] += 1
        if root_set <= NO_OBSERVER_CATEGORIES:
            row['unobserved'] += 1
            unobserved.append((read, read_roots))
        for category in sinks:
            top_sinks[(category, roots[category][0])] += 1
        stayed.append((read, read_roots))

    print('\n== by register ==')
    print('%-10s %7s %7s %7s %7s %7s %9s %10s' % (
        'unit', 'reads', 'entry', 'range', 'post', 'place', 'vararg', 'unobserved'))
    for unit, row in sorted(rows.items(), key=lambda item: -item[1]['reads']):
        print('%-10s %7d %7d %7d %7d %7d %9d %10d' % (
            unit, row['reads'], row['entry'], row['range_entry'],
            row['post_call'], row['placeholder'], row['vararg_only'],
            row['unobserved']))

    print('\n== terminal roots ==')
    for category, count in root_histogram.most_common():
        print('  %-20s %6d' % (category, count))

    print('\n== top sinks ==')
    for (category, detail), count in top_sinks.most_common(args.top):
        print('  %-18s %6d  %s' % (category, count, detail))

    print('\n== reads with no observer (%d) ==' % len(unobserved))
    grouped = collections.defaultdict(list)
    for read, roots in unobserved:
        grouped[(read.function, read.kind.split(':')[0])].append(
            (read, roots))
    shown = 0
    for (function, kind), items in sorted(
            grouped.items(), key=lambda item: -len(item[1])):
        if shown >= args.top:
            break
        shown += 1
        read, roots = items[0]
        print('  %-24s %-12s x%-3d e.g. %s %s[%d:%d] line %d' % (
            function, kind, len(items), read.value, read.unit, read.offset,
            read.width, read.line))
        for category, detail in roots.items():
            print('      [%s] %s' % (category, detail))

    if args.examples:
        print('\n== example chains ==')
        groups: dict[tuple, list] = collections.defaultdict(list)
        for read, roots in stayed:
            key = (read.kind.split(':')[0], first_hops(tracer, read)[0]
                   if first_hops(tracer, read) else 'none')
            if len(groups[key]) < args.examples:
                groups[key].append((read, roots))
        for key, items in sorted(groups.items()):
            for read, roots in items:
                print('\n%s %s:%s %s[%d:%d] line %d' % (
                    read.kind, read.function, read.value, read.unit,
                    read.offset, read.width, read.line))
                for category, detail in roots.items():
                    witness = tracer.roots(
                        (read.function, read.value, None))[category][1]
                    print('  [%s] %s' % (category, detail))
                    print('    ' + collapse(witness))
    return 0


if __name__ == '__main__':
    sys.exit(main())
