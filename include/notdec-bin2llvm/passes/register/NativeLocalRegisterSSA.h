#pragma once

#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace notdec::bin2llvm {

// 函数内局部 Range SSA（阶段 1）。
//
// 输入：已完成栈帧改写、寄存器仍是全局变量的模块。
// 输出：每个函数内部
//   - 寄存器读 / 部分读 / 部分写 / 整寄存器写都换成普通 SSA 值（区间拼装用
//     标准 trunc/zext/shl/lshr/and/or）；
//   - 函数入口读表示为整宽 notdec.reg.entry(REG)（被忽略寄存器保持普通 load）；
//   - 调用点前表示为 notdec.reg.call_in，调用点后 callee 可能改写的位段用
//     notdec.reg.call_out(REG, off, pre, callsiteId) 表示；
//   - 每个被改写 range 在 ret 处用 notdec.reg.exit 锚点承载，其余死写删除；
// 随后运行标准 LLVM 局部化简（InstCombine + BDCE + SimplifyCFG）并写出稀疏
// SCC 结构效应摘要 !notdec.register.summary 供阶段 2 消费。
struct NativeLocalRegisterSSAOptions {
  // 由 ABI 或调用方补充的忽略寄存器（通常含栈指针）。
  std::set<std::string> IgnoredRegisters;
  // 可选：外部函数原型 JSON。原型决定已知外部 callee 的参数/返回槽与 clobber 集合。
  std::string ExternalPrototypesJsonPath;
  // 内联外部原型：在默认内置表与 JSON 之上合并（同名覆盖 JSON）。
  NativeExternalPrototypeMap ExternalPrototypes;
  // 逐调用点语义覆盖（noreturn / 间接调用输入槽 / 变参尾参个数）。
  std::vector<NativeCallsiteHint> CallsiteHints;
  // 声明级 preserved 寄存器槽（仅对声明 isDeclaration() 生效）。
  std::map<std::string, std::vector<NativeRegisterSlotSpec>>
      FunctionPreserves;
  // 按函数钉死的输入/输出寄存器（仅用于显式返回槽冲突扣除）。
  std::map<std::string, NativeSignaturePin> PinnedSignatures;
  // 调用点证据升级（B2：支配分支守卫消费的 LocalDefinition）关闭开关。
  // B1（全入边判零守卫的死零 PHI）是纯路径常量证明，不受此开关影响。
  bool Sound = false;
  bool AttachMetadata = false;
  // 把稀疏 SCC 结构效应事实写到 !notdec.register.summary（Phase 2 消费）。
  bool AttachFactsMetadata = true;
  // 保留字段（配置兼容，始终忽略；出口锚点裁剪由 Phase 2 负责）。
  bool UseLiveOutFacts = false;
  bool PrintSummary = false;
  // 阶段 1b：跑 InstCombine + BDCE + SimplifyCFG。
  bool RunStandardSimplification = true;
  // 前置规整：栈 canary 清理、寄存器指针 PHI load 规整、x87 窗口规整、
  // 变参序言恢复。
  bool RunPreNormalization = true;
  // 变参序言恢复 + 立即把函数改成变参签名。hexx64 上还在修（见 plan §6.15），
  // 先默认关闭；打开前必须确认 va_start 与签名同步、以及重类型化没有 UAF。
  bool EnableVarArgRecovery = false;
};

struct NativeLocalRegisterSSASummary {
  uint64_t FunctionsSeen = 0;
  uint64_t LoadsSeen = 0;
  uint64_t LoadsReplaced = 0;
  uint64_t PhisCreated = 0;
  uint64_t DeadStoresRemoved = 0;
  // 剩下的寄存器读 / 写（应当只剩入口锚点、未解析读和被忽略寄存器）。
  uint64_t RemainingRegisterLoads = 0;
  uint64_t RemainingRegisterStores = 0;
  uint64_t RemainingPartialReads = 0;
  uint64_t RemainingPartialWrites = 0;
  uint64_t CallOutNodes = 0;
  uint64_t CallInNodes = 0;
  uint64_t ExitAnchors = 0;
  uint64_t EntryReads = 0;
};

NativeLocalRegisterSSASummary
runNativeLocalRegisterSSA(llvm::Module &module,
                          const NativeLocalRegisterSSAOptions &options = {});

void printNativeLocalRegisterSSASummary(
    const NativeLocalRegisterSSASummary &summary, llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
