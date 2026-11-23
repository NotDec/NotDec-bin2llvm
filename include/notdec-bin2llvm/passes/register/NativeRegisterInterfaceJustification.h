#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace llvm {
class Function;
class Module;
class raw_ostream;
} // namespace llvm

namespace notdec::bin2llvm {

// "接口可证明性"分析（M0 只读）：
//   useful = 值能否从真正的可观察 sink 反向到达；
//   fed    = 形参是否在某个调用点被真实来源喂过。
// 结论用于裁剪内部函数的返回槽绑定/形参，外部可见函数和 pinned 签名不动。
struct NativeRegisterInterfaceJustificationOptions {
  bool Report = false;
  // 不允许裁剪的函数（用户 pin / confirmed 原型 / 强制 external）。
  const std::set<std::string> *PinnedFunctions = nullptr;
};

struct NativeRegisterInterfaceJustificationSummary {
  uint64_t Functions = 0;
  uint64_t Params = 0;
  uint64_t UsefulParams = 0;
  uint64_t FedParams = 0;
  uint64_t DroppedParams = 0;
  // 细分：callee 内没用的形参 / callee 内有用但所有调用点都没真实值。
  uint64_t DroppedParamsUnused = 0;
  uint64_t DroppedParamsUnfed = 0;
  uint64_t DroppedParamsNoUses = 0;
  // 成本过滤后的实际候选：removed_bare_reads > added_reads 才裁。
  uint64_t DroppedParamsBeneficial = 0;
  uint64_t DroppedParamsCostRejected = 0;
  uint64_t ReturnFields = 0;
  uint64_t UsefulReturnFields = 0;
  uint64_t DroppedReturnFields = 0;
  uint64_t Values = 0;
  uint64_t UsefulValues = 0;
  uint64_t BareReads = 0;
  uint64_t UsefulBareReads = 0;
  uint64_t DeadBareReads = 0;
};

struct NativeInterfaceJustification {
  // function name -> 需要删除的形参下标 / 返回字段下标。
  std::map<std::string, std::vector<unsigned>> DroppedParams;
  // DroppedParams 的子集：callee 内没有任何 sink 路径用到的形参。这些形参
  // 删除时不需要补裸读，直接用类型零值替换 uses（与返回字段裁剪同理）。
  std::map<std::string, std::vector<unsigned>> UnusedParams;
  std::map<std::string, std::vector<unsigned>> DroppedReturns;
  NativeRegisterInterfaceJustificationSummary Summary;
  // 诊断用的例子（已排序，最多 8 条）。
  std::vector<std::string> Examples;
  std::vector<std::string> UsefulBareReadExamples;
  std::vector<std::string> DeadBareReadExamples;
};

// 分析 module（应为签名重写后的显式 SSA 形态）。不修改 IR。
NativeInterfaceJustification justifyNativeRegisterInterface(
    llvm::Module &module,
    const NativeRegisterInterfaceJustificationOptions &options = {});

void printNativeRegisterInterfaceJustification(
    const NativeInterfaceJustification &result, llvm::raw_ostream &os);

struct NativeInterfaceJustificationApplySummary {
  uint64_t ReturnFieldsCleared = 0;
  uint64_t ParamsDropped = 0;
};

// 把 justification 结论落到 IR（M2，只处理返回字段）：被裁字段在 ret 上的
// insertvalue 绑定改成类型零值（字段本身保留在 struct 里，避免改函数类型；
// 它的消费者按分析结论本来就不可观察）。
// 形参裁剪（M3）是内部重载，见 lib/passes/register/RegisterEliminationInternal.h：
// 它需要 SignatureShape 才能决定被裁形参的寄存器/宽度。
NativeInterfaceJustificationApplySummary
applyNativeRegisterInterfaceJustification(
    llvm::Module &module, const NativeInterfaceJustification &result);

// 外部可见：非 internal linkage、地址被取、`!notdec.abi` conventions=external。
bool isNativeRegisterInterfaceExternallyVisible(const llvm::Function &function);

} // namespace notdec::bin2llvm
