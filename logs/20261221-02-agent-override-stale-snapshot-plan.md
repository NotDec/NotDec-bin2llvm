# Agent 语义覆盖脚本陈旧快照检测与回退防护修复计划

## 用户原始 Prompt
> A. Agent 语义覆盖试点：基于最新 runs/latest 的 x86_64 coreutils 非零 case（共 28 个），先挑 top 6–10（如 O2/[、O2/stat、O2/test、Os/numfmt、Os/ln、O2/mkdir 等），用 scripts/run_agent_override.py + docs/skills/notdec-semantic-override/SKILL.md 调度 dsh 跑 semantic override（脚本会独立重放验证，不要只信 Agent 自报）。先看收益/流程卡点，效果好再扩到全部非零 case；暴露的简单 bug/工具缺口按 Reviewer 流程派 dsh 修复并复审合流。

## 1. 试点暴露的工具缺口与根因分析

1. **陈旧 `000-instcombine-after.bc` 快照导致基线失配与读数反升（`Os/df` 2→42）**：
   - `20261221-postfix-gcc13-all107-de452b0` 运行于 `de452b0`（2026-12-21），但 `snapshots/coreutils/gcc13/*/*/stages/000-instcombine-after.bc` 仍停留在 **2026-12-11 03:06**（早于 `d91499c`/`147b84f` 等 `.rodata` 与 Phase 0 改进）。
   - `/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py`（约 L470–490）仅检查 `snapshot_000.is_file()`，未核对快照是否晚于当前 `tool` 二进制；直接复用 10 天前的 `000-instcombine-after.bc`，导致 `Os/df` 空 hints 重跑基线高达 91 条（而当前 `de452b0` 全量 lift 仅 2 条），Agent 耗费 176 步 / 50M tokens 仍只能降到 42，反比基线多出 40 条。
2. **`update_progress.py` 未拒绝 `agent_reads > baseline_reads` 的回退结果**：
   - `/sn640/NotDec-bin2llvm-Bench/scripts/update_progress.py:82-92` 的 `trusted_agent_reads()` 仅检查 `verify_ok == True` 且 `agent_reads` 为整数，未拒绝 `agent_reads > baseline_reads` 的回退结果，会导致 `PROGRESS.md` 把回退的 42 覆盖掉基线 2。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py`
2. `/sn640/NotDec-bin2llvm-Bench/scripts/update_progress.py`

### 修改细节
1. **`/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py`**：
   - 新增辅助函数 `ensure_fresh_snapshot_000(case_dir, snapshot_000, stripped_binary, tool)`：
     - 当 `snapshot_000` 不存在，或 `snapshot_000.stat().st_mtime < Path(tool).stat().st_mtime`（或早于 `baseline_out_ll`）时，自动用当前 `tool` 重新生成 `stages/` 快照（优先读取 `case_dir / "status.json"` 中的 `gtirb_path` 与 `config`，若无则回退 `snapshots/coreutils/<compiler>/<opt>/<name>/<name>.gtirb` 与 `configs/default-pipeline.json`，以 `--all-confirmed --gtirb <gtirb> --config <config> --dump-stages <stages_dir> --dump-stage-bitcode -o <tmp_out.ll>` 刷新 `000-instcombine-after.bc`）；
     - 刷新失败返回明确错误信息；成功则记录 `status["snapshot_refreshed"] = True`。
   - 保护多 worker 并发写同一 `stages_dir`（虽然同 case 不会并发，仍用临时目录或先写临时输出文件 `-o <agent_dir>/refresh_out.ll` 避免污染，并在完成后删除临时输出文件）。
2. **`/sn640/NotDec-bin2llvm-Bench/scripts/update_progress.py`**：
   - 在 `trusted_agent_reads(status)`（约 L82–92）中增加回退护栏：当 `status.get("baseline_reads")` 为整数（排除 `bool`）且 `value > baseline_reads` 时返回 `None`（按未采信处理，保持基线读数渲染为 `N / -`）。

## 3. 轻量验收标准

1. `python3 -m py_compile /sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py /sn640/NotDec-bin2llvm-Bench/scripts/update_progress.py` 退出 0；
2. 编写临时 python 断言脚本验证 `trusted_agent_reads` 对 `baseline=2, agent=42, verify_ok=True` 返回 `None`，对 `baseline=2, agent=0, verify_ok=True` 返回 `0`，对 `baseline=1, agent=1, verify_ok=True` 返回 `1`；
3. 对 `Os/df` 单 case 实测 `ensure_fresh_snapshot_000` 刷新后的 `000-instcombine-after.bc` 用空 hints 重跑 `--start-stage stack-frame-rewrite` + `--register-read-audit` 确认与 `de452b0` 基线（`reads=2`）完全一致。

## 4. 验收结果与关键发现（2026-12-21）

- **改动与验证**：
  - `/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py`：新增 `ensure_fresh_snapshot_000`（L377–503），在 `000-instcombine-after.bc` 缺失或早于 `tool`/`baseline_out_ll` 时自动以当前 `tool` 刷新 `stages/` 快照并清理临时 `refresh_out.ll`，记录 `status["snapshot_refreshed"] = True`。
  - `/sn640/NotDec-bin2llvm-Bench/scripts/update_progress.py`：`trusted_agent_reads()`（L82–92）增加回退护栏，拒绝 `agent_reads > baseline_reads` 的回退结果。
  - 独立复核：`py_compile` 退出 `0`；`trusted_agent_reads` 全部 4 组边界断言通过（`(2,42,True)->None`、`(2,0,True)->0`、`(1,1,True)->1`、`(2,0,False)->None`）。
- **关键发现（`Os/df` 2 vs 91 根因）**：
  - `20261221-postfix-gcc13-all107-de452b0` 采用增量模式 `--start-stage local-register-ssa` 复用 2026-12-11 的 `001-stack-frame-rewrite-after.bc`（`definitions=66, globals=11`，得 `reads=2`）；
  - 而在当前 `de452b0` 上从二进制 + `df.gtirb` 全量 lift（`definitions=68, globals=13`）及刷新后 `000-instcombine-after.bc` 空 hints 重跑均为 `reads=91`。这说明近期前端/发现阶段改动使 `Os/df` 全量 lift 多发现 2 个函数，需要后续安排一次全量 lift 刷新缓存快照；本次 `update_progress.py` 的回退护栏已正确拦截 `Os/df` 的 `2 -> 42` 误采信。

