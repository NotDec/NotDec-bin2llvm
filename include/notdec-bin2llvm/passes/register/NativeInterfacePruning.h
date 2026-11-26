#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <set>
#include <string>
#include <vector>

namespace llvm {
class Function;
class Module;
class Value;
class raw_ostream;
} // namespace llvm

namespace notdec::bin2llvm {

// interface-pruning 分析：在 register-elimination 之后、显式 SSA 上做
// value-level 的 useful/fed 判定。只读，不修改 IR。
struct NativeInterfacePruningOptions {
  bool Report = false;
  // 不允许裁剪的函数（用户 pin / confirmed 原型 / 强制 external）。
  const std::set<std::string> *PinnedFunctions = nullptr;
};

struct NativeInterfacePruningSummary {
  uint64_t Functions = 0;
  uint64_t Params = 0;
  uint64_t UsefulParams = 0;
  uint64_t UnusedParams = 0;
  uint64_t ReturnFields = 0;
  uint64_t UsefulReturnFields = 0;
  uint64_t DroppedReturnFields = 0;
  uint64_t Values = 0;
  uint64_t UsefulValues = 0;
  uint64_t RegisterReads = 0;
  uint64_t UsefulRegisterReads = 0;
  uint64_t DeadRegisterReads = 0;
};

struct NativeInterfacePruningResult {
  // function name -> 下标。
  std::map<std::string, std::vector<unsigned>> DroppedParams;
  std::map<std::string, std::vector<unsigned>> UnusedParams;
  std::map<std::string, std::vector<unsigned>> DroppedReturns;
  NativeInterfacePruningSummary Summary;
  std::vector<std::string> Examples;
  std::vector<std::string> UsefulRegisterReadExamples;
  std::vector<std::string> DeadRegisterReadExamples;
  // 分析时被判为 useful 的值；不在集合里的 instruction 是 dead。
  std::set<const llvm::Value *> UsefulValues;
};

NativeInterfacePruningResult analyzeNativeInterface(
    llvm::Module &module,
    const NativeInterfacePruningOptions &options = {});

void printNativeInterfacePruning(const NativeInterfacePruningResult &result,
                                 llvm::raw_ostream &os);

struct NativeInterfacePruningApplySummary {
  uint64_t FunctionsRebuilt = 0;
  uint64_t ReturnFieldsRemoved = 0;
  uint64_t ParamsRemoved = 0;
  uint64_t SkippedFunctions = 0;
  // 跳过原因（每个函数只记第一个）：non_call_user / unsupported_call /
  // arg_count / non_extract_user。
  std::map<std::string, uint64_t> SkipReasons;
};

// 类型级删除：返回 struct 去掉 dropped 字段（全删光 → void）；形参从签名
// 删除。不产生常量 0；不可删的调用点/用户保守跳过。
NativeInterfacePruningApplySummary applyNativeInterfacePruning(
    llvm::Module &module, const NativeInterfacePruningResult &result,
    bool removeReturnFields, bool removeParams);

// 删除 !useful 且没有用户的纯值链（寄存器读/partial_read、notdec 值 helper、
// 纯运算/phi/select/insert-value 等）。不删 store/未知内存 load/keep 标记。
uint64_t eraseDeadInterfaceValueChains(
    llvm::Module &module, const NativeInterfacePruningResult &result);

// 顶层字段敏感化：把 extractvalue(phi/select/insertvalue, i) 折成
// 每个 incoming/arm 上的 extractvalue(..., i) 或对应的标量 phi/select。
// 这样 call 返回 struct 的用户不再是整块 phi，而是逐字段 extract，
// interface-pruning 的 type-level 裁剪才能按字段进行。
uint64_t scalarizeAggregateExtracts(llvm::Module &module);

bool isInterfacePruningExternallyVisible(const llvm::Function &function);

} // namespace notdec::bin2llvm
