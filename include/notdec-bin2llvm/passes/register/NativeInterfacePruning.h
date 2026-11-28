#pragma once

#include <cstdint>
#include <map>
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
  // function name -> 下标。Kept 是函数体重建直接使用的接口；Dropped/Unused 是
  // 同一份闭包的补集，便于报告和断言。
  std::map<std::string, std::vector<unsigned>> KeptParams;
  std::map<std::string, std::vector<unsigned>> KeptReturns;
  std::map<std::string, std::vector<unsigned>> UnusedParams;
  std::map<std::string, std::vector<unsigned>> DroppedReturns;
  NativeInterfacePruningSummary Summary;
  std::vector<std::string> Examples;
  std::vector<std::string> UsefulRegisterReadExamples;
  std::vector<std::string> DeadRegisterReadExamples;
  // 分析时被判为 useful 的值；不在集合里的 instruction 是 dead。
  std::set<const llvm::Value *> UsefulValues;
  // va_list 完全未被消费的内部 vararg 函数：重建调用点时裁掉全部 vararg 尾参。
  std::set<std::string> PrunedVarArgTails;
};

NativeInterfacePruningResult analyzeNativeInterface(
    llvm::Module &module,
    const NativeInterfacePruningOptions &options = {});

struct NativeInterfaceMaterializeSummary {
  uint64_t Functions = 0;
  uint64_t ParamsRemoved = 0;
  uint64_t ReturnFieldsRemoved = 0;
};

// 按闭包结果一次性函数体重建：建新函数（新签名）、on-demand clone body、
// 批量替换旧函数。只复制闭包里的值；死链不会出现在新函数里。
NativeInterfaceMaterializeSummary materializeNativeInterfaces(
    llvm::Module &module, const NativeInterfacePruningResult &result);

void printNativeInterfacePruning(const NativeInterfacePruningResult &result,
                                 llvm::raw_ostream &os);

bool isInterfacePruningExternallyVisible(const llvm::Function &function);

} // namespace notdec::bin2llvm
