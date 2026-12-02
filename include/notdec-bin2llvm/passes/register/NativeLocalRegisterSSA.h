#pragma once

#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"

#include <cstdint>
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
// 输入：已完成栈帧/变参/前置规整、寄存器仍是全局变量的模块。
// 输出：每个函数内部
//   - 寄存器读 / 部分读 / 部分写 / 整寄存器写都换成普通 SSA 值（区间拼装用
//     标准 trunc/zext/shl/lshr/and/or，不再生成不透明的 reg.extract/insert）；
//   - 调用点之后、callee 可能改写的位段用 notdec.reg.call_out(REG, off, pre)
//     表示（callee 不写的位段直接沿用 pre）；
//   - 函数入口读保留为 @REG 的寄存器读（后续阶段会换成 notdec.reg.entry）；
//   - 每个 range 的最后一次写保留为出口锚点（@REG store），其余死写删除；
// 然后跑一遍 InstCombine + BDCE + SimplifyCFG。
//
// 本阶段完全不改函数签名，也不做跨函数分析；见
// logs/20261201-01-local-ssa-deferred-interface-plan.md。
struct NativeLocalRegisterSSAOptions {
  // 由 ABI 或调用方补充的忽略寄存器（通常含栈指针）。
  std::set<std::string> IgnoredRegisters;
  // 可选：外部函数原型 JSON（与 register-elimination 的 external_prototypes
  // 同一份文件）。原型只影响"已知外部 callee 是否可能写某个寄存器"的判断。
  std::string ExternalPrototypesJsonPath;
  // 内联外部原型：在默认内置表与 JSON 之上合并（同名覆盖 JSON）。
  NativeExternalPrototypeMap ExternalPrototypes;
  // 逐调用点语义覆盖（noreturn / 间接调用输入槽 / 变参尾参个数）。
  std::vector<NativeCallsiteHint> CallsiteHints;
  bool AttachMetadata = false;
  // 把 pre-pass 的结构效应事实写到 !notdec.register.summary（Phase 2 消费）。
  bool AttachFactsMetadata = true;
  // 出口锚点按只读活跃性（LiveOut）裁剪：pre-pass 多跑一遍 top-down liveness。
  // 仅供 Phase 1 的回放 A/B 验证使用；目标架构里这层判断由 Phase 2 的只读
  // demanded/liveness 分析负责。
  bool UseLiveOutFacts = false;
  bool PrintSummary = false;
  // 阶段 1b：跑 InstCombine + BDCE + SimplifyCFG。
  bool RunStandardSimplification = true;
  // 前置规整：栈 canary 清理、寄存器指针 PHI load 规整、x87 窗口规整、
  // 变参序言恢复（与旧 register-elimination 的前置步骤保持一致）。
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
