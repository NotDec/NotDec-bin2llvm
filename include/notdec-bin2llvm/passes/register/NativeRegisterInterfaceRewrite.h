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

// Phase 3：延后接口重建。
//
// 输入是 Phase 1 的边界 IR（notdec.reg.entry/call_in/call_out/exit）与
// Phase 2 的只读被观察位结果。本 pass：
//   1. 用 buildDemandSignatureShapes 按现有 shape 规则推出每个函数的接口；
//   2. 重建内部函数的函数类型（换 Function 对象、搬函数体）；
//   3. 把 entry 节点换成形参、exit 节点换成返回槽、call_in/call_out 换成
//      调用实参/返回值；
//   4. 外部/间接调用暂时保持原寄存器接口：call_in 值在调用前落寄存器写，
//      call_out 在调用后落寄存器读（语义等价，接口类型化留给后续阶段）；
//   5. 删除边界节点与声明，跑 InstCombine/BDCE 收口。
//
// 分析仍然是只读的：被观察位分析在本 pass 内部跑一遍，不在阶段之间传可变状态。
struct NativeRegisterInterfaceRewriteOptions {
  bool PrintSummary = false;
  bool Sound = false;
  std::string ExternalPrototypesJsonPath;
  // 内联外部原型：在默认内置表与 JSON 之上合并（同名覆盖 JSON）。
  NativeExternalPrototypeMap ExternalPrototypes;
  // 按函数钉死的输入/输出寄存器；Params/Returns 各自可选（缺省保留自动
  // 推断，显式空数组精确表示 0 参/void）。Phase 3 判是否钉死返回槽用
  // !hasPinnedReturns（仅看 Returns.has_value()）。
  std::map<std::string, NativeSignaturePin> PinnedSignatures;
  // 强制内部函数按外部/内部调用约定解释接口。
  std::set<std::string> ForcedExternalAbiFunctions;
  std::set<std::string> ForcedInternalAbiFunctions;
  // 逐调用点语义覆盖（变参尾参个数 / 间接调用输入输出槽）。
  std::vector<NativeCallsiteHint> CallsiteHints;
  // 声明级 preserved 寄存器槽（仅对声明 isDeclaration() 生效）。
  std::map<std::string, std::vector<NativeRegisterSlotSpec>>
      FunctionPreserves;
  std::set<std::string> IgnoredRegisters;
  // 只推导/打印接口，不动 IR（调试用）。
  bool DryRun = false;
};

struct NativeRegisterInterfaceRewriteSummary {
  uint64_t FunctionsSeen = 0;
  uint64_t FunctionsRewritten = 0;
  uint64_t CallsRewritten = 0;
  uint64_t ExternalCallsMaterialized = 0;
  uint64_t EntryNodes = 0;
  uint64_t CallInNodes = 0;
  uint64_t CallOutNodes = 0;
  uint64_t ExitNodes = 0;
  uint64_t FallbackRegisterReads = 0;
  uint64_t MissingArgs = 0;
  uint64_t SkippedVarArgFunctions = 0;
  uint64_t RemainingBoundaryNodes = 0;
};

NativeRegisterInterfaceRewriteSummary runNativeRegisterInterfaceRewrite(
    llvm::Module &module,
    const NativeRegisterInterfaceRewriteOptions &options = {});

void printNativeRegisterInterfaceRewriteSummary(
    const NativeRegisterInterfaceRewriteSummary &summary,
    llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
