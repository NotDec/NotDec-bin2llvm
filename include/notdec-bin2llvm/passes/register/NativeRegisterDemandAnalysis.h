#pragma once

#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"

#include "llvm/ADT/APInt.h"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace llvm {
class CallBase;
class CallInst;
class Module;
class raw_ostream;
} // namespace llvm

namespace notdec::bin2llvm {

// Phase 2：在局部 Range SSA 的符号边界 IR 上做**纯只读**跨函数分析。
//
// 不再有寄存器全局的读写可以扫描，所以：
//   - 结构效应（MayBeDefined / MayBeEntry / MayUseEntry / NoReturn）来自
//     Phase 1 pre-pass 写在 `!notdec.register.summary` 上的事实。本分析**不改**
//     IR，也不重算这些事实。
//   - 本阶段真正计算的是值层的按位 demanded bits 与跨函数活跃性：
//       * 从函数内可观察 sink（store/branch/call 实参/ret）与 ABI 根出发；
//       * 沿 SSA def-use 边反向传播到 entry / call_in / call_out；
//       * call_out 的被观察位按 callee 的 MayBeDefined 路由到 callee 的 exit 值
//         （LiveOut + exit 值被观察位），未写位回流到 pre；
//       * 外部/未知 callee 的 call_out 被观察位：ABI 输出槽位由调用返回值承载，
//         其余位落边界寄存器读（Phase 3 物化）。
//   单调 worklist，只做按位 `|=`，一遍收敛。见
//   logs/20261201-01-local-ssa-deferred-interface-plan.md §2.4。
//
// 产出：每函数 × 寄存器的 EntryDemanded / LiveOut / BoundaryRead /
// ExternalReturn 位掩码，供 Phase 3 的接口重建直接消费。
struct NativeRegisterDemandOptions {
  std::set<std::string> IgnoredRegisters;
  // carrier-first（与旧 sound 模式一致）：内部函数所有 MayBeDefined 位先当
  // LiveOut，接口只多不少。
  bool Sound = false;
  bool PrintSummary = false;
  // 外部函数原型：默认内置表 + JSON + 内联覆盖（内联优先级最高）。
  std::string ExternalPrototypesJsonPath;
  NativeExternalPrototypeMap ExternalPrototypes;
  // 按函数钉死的输入/输出寄存器；Params/Returns 各自可选（缺省保留自动
  // 推断，显式空数组精确表示 0 参/void）。Phase 2 判是否钉死返回槽用
  // !hasPinnedReturns（仅看 Returns.has_value()）。
  std::map<std::string, NativeSignaturePin> PinnedSignatures;
  // 逐调用点语义覆盖：间接调用点的显式返回槽（含空列表 = void）在
  // Phase 2 也必须可见，否则 call_out 会被当成 ABI 返回值并给跳板注入
  // 无用的返回槽。
  std::vector<NativeCallsiteHint> CallsiteHints;
  // 声明级 preserved 寄存器槽（仅对声明 isDeclaration() 生效）。
  std::map<std::string, std::vector<NativeRegisterSlotSpec>>
      FunctionPreserves;
  // 强制内部函数按外部/内部调用约定解释接口。
  std::set<std::string> ForcedExternalAbiFunctions;
  std::set<std::string> ForcedInternalAbiFunctions;
};

struct NativeRegisterDemandRegisterFacts {
  std::string Name;
  llvm::APInt MayBeDefined;
  llvm::APInt MayBeEntry;
  llvm::APInt MayUseEntry;
  // 入口处真正被观察到的位（取代旧 MayUseEntry 作为形参宽度依据）。
  llvm::APInt EntryDemanded;
  // 数据流从入口值请求过的全部位（MayUseEntry 过滤之前）。接口重建用它决定
  // 哪些"没被任何参数/返回值覆盖"的位需要落寄存器读：未被请求的位一定没人
  // 观察，直接填 0，不再生成 read-modify-write 的整宽 gap read。
  llvm::APInt EntryObserved;
  // 函数退出时 caller 还会观察的位。
  llvm::APInt LiveOut;
  // 入口被观察位里"可能仍是入口值、且被本函数改写过"的位（旧 ReturnEntryMask）。
  llvm::APInt ReturnEntry;
  // 出口需要、但没有值通道的位（call-clobbered / 无 exit 锚点）：Phase 3 落
  // 寄存器读。
  llvm::APInt BoundaryRead;
  // 外部调用后、由 ABI 输出槽位承载的位（Phase 3 用调用返回值填）。
  llvm::APInt ExternalReturn;
};

struct NativeRegisterDemandFunctionFacts {
  std::string FunctionName;
  bool NoReturn = false;
  std::map<std::string, NativeRegisterDemandRegisterFacts> Registers;
};

// 单个调用点的被观察位事实（Phase 3 接口重建按调用点消费）。
struct NativeRegisterDemandCallsiteFacts {
  const llvm::CallBase *Call = nullptr;
  std::string CalleeName;
  // 外部 callee：由这次调用的返回值承载的 ABI 输出位（寄存器坐标）。
  std::map<std::string, llvm::APInt> ExternalReturn;
  // callee 入口需要、但调用点没有 call_in 证据锚点承载的位：Phase 3 落该
  // 调用点的寄存器读。
  std::map<std::string, llvm::APInt> MissingEntry;
};

// 由被观察位事实按现有 shape 规则推出的"将要重建的接口"（Phase 3 的输入）。
struct NativeRegisterDemandShapeFacts {
  std::string FunctionName;
  unsigned Params = 0;
  unsigned Returns = 0;
  bool VarArg = false;
  std::map<std::string, int64_t> ParamWidths;
  std::map<std::string, int64_t> ReturnWidths;
};

struct NativeRegisterDemandSummary {
  std::vector<NativeRegisterDemandFunctionFacts> Functions;
  std::vector<NativeRegisterDemandCallsiteFacts> Callsites;
  std::vector<NativeRegisterDemandShapeFacts> Shapes;
  // 每个 call_out 节点在节点坐标 [0, BitWidth) 上被 Phase 2 实际观察到的
  // 位掩码。Phase 3 只对这里非零的位落 clobber_read。
  std::map<const llvm::CallInst *, llvm::APInt> CallOutObserved;
  uint64_t DemandedValues = 0;
  uint64_t CallOutEdges = 0;
  uint64_t ExternalBoundaryReadBits = 0;
  // callee 入口需要的位在某个调用点没有 call_in 证据锚点承载的次数（诊断：
  // 应为 0；不为 0 说明局部 SSA 的 call_in 覆盖漏了）。
  uint64_t MissingEntryChannelBits = 0;
  // 只读自检：分析前后模块的指令数/命名元数据数不变。
  bool IrUnchanged = true;
};

NativeRegisterDemandSummary
runNativeRegisterDemandAnalysis(llvm::Module &module,
                                const NativeRegisterDemandOptions &options = {});

void printNativeRegisterDemandSummary(
    const NativeRegisterDemandSummary &summary, llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
