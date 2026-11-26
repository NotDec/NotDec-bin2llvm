#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace llvm {
class Function;
class Instruction;
class Module;
class raw_ostream;
class StringRef;
class Value;
} // namespace llvm

namespace notdec::bin2llvm {

// 残留寄存器读的源头审计（只读）。见
// logs/20261126-02-native-interface-pruning-unified-plan.md §3.5。

enum class RegisterReadKind {
  Entry,
  RangeEntry,
  PostCall,
  Placeholder,
};

enum class RegisterReadRootKind {
  // 真 sink。
  ExternalArgument,
  IndirectArgument,
  VarArgArgument,
  AbiReturn,
  ObservableStore,
  ControlFlow,
  AddressUse,
  IntrinsicArgument,
  // 边界 / 无观察者。
  NoDirectCaller,
  Dead,
  Cycle,
  Unknown,
};

struct RegisterReadRoot {
  RegisterReadRootKind Kind = RegisterReadRootKind::Dead;
  const llvm::Function *Function = nullptr;
  const llvm::Instruction *Instruction = nullptr;
  std::string Detail;
};

struct RegisterReadProvenance {
  const llvm::Function *Function = nullptr;
  const llvm::Instruction *Read = nullptr;
  std::string Unit;
  uint64_t Offset = 0;
  uint64_t Width = 0;
  RegisterReadKind Kind = RegisterReadKind::Entry;
  bool Unobserved = false;
  std::string SurvivalReason;
  std::vector<RegisterReadRoot> Roots;
};

struct RegisterReadProvenanceOptions {
  // 预留：S4 的 va_list 消费分类。
  bool VarArgConsumption = false;
  // 单条读的 DFS 节点预算，防止最坏情况图遍历失控。
  uint64_t MaxNodes = 2000000;
  // 默认输出里每类给出多少条例子。
  unsigned Examples = 2;
};

// 变参 callee 对 va_list 的消费状态（S4 报告）。
enum class VarArgConsumptionKind {
  NoVaStart,           // 变参但没有 llvm.va_start
  Unused,              // va_start 的指针没有被任何消费者使用
  UnusedButIndirect,   // Unused，但函数体有间接调用（IR 可能丢了 va_list 实参）
  ConsumedExternal,    // va_list 到达外部函数
  ConsumedIndirect,    // va_list 到达间接调用
  Bounded,             // 只被可直接计数的 load 消费
  Escaped,             // 存内存/返回/其它无法追踪
};

struct VarArgConsumptionInfo {
  VarArgConsumptionKind Kind = VarArgConsumptionKind::NoVaStart;
  uint64_t MaxEndBits = 0;
  std::string Detail;
};

struct RegisterReadAuditSummary {
  uint64_t Reads = 0;
  uint64_t EntryReads = 0;
  uint64_t RangeEntryReads = 0;
  uint64_t PostCallReads = 0;
  uint64_t Placeholders = 0;
  uint64_t Unobserved = 0;
  // 无观察者读的死链终点：真正没人用的值 vs 环。
  uint64_t UnobservedDead = 0;
  uint64_t UnobservedCycle = 0;
  // 寄存器名 -> 读数。
  std::map<std::string, uint64_t> Units;
  // 终点类别名 -> 到达该终点的读数（同一读可计入多类）。
  std::map<std::string, uint64_t> Sinks;
  // 变参 callee -> 消费状态；以及从图里看到的 vararg 实参边数。
  std::map<const llvm::Function *, VarArgConsumptionInfo> VarArgConsumption;
  std::map<const llvm::Function *, uint64_t> VarArgCallSites;
};

// 消费状态的稳定名字（用于报告/JSON）。
const char *varArgConsumptionKindName(VarArgConsumptionKind kind);

// 单个变参 callee 的 va_list 消费分类（供 interface-pruning 的尾参裁剪使用）。
VarArgConsumptionInfo classifyVarArgFunction(const llvm::Function &function);

// 分析一次模块；结果由对象持有，`reads()` 按 IR 顺序返回。
class RegisterReadProvenanceAnalysis {
public:
  explicit RegisterReadProvenanceAnalysis(
      llvm::Module &module,
      const RegisterReadProvenanceOptions &options = {});
  ~RegisterReadProvenanceAnalysis();

  RegisterReadProvenanceAnalysis(const RegisterReadProvenanceAnalysis &) =
      delete;
  RegisterReadProvenanceAnalysis &
  operator=(const RegisterReadProvenanceAnalysis &) = delete;

  const std::vector<RegisterReadProvenance> &reads() const;
  const RegisterReadAuditSummary &summary() const;

  // 汇总：一行总量 + 按寄存器/终点/无观察者分组的简表。
  void print(llvm::raw_ostream &os) const;
  // 单条读的完整链：`function:value[,field]` 或 `function@line`。
  bool printTrace(llvm::StringRef functionValue, llvm::raw_ostream &os) const;

private:
  struct Impl;
  std::unique_ptr<Impl> Impl_;
};

} // namespace notdec::bin2llvm
