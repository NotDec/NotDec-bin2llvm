#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace notdec::bin2llvm {

struct NativeRegisterFinalCleanupOptions {
  bool RunGlobalDCE = true;
  bool PrintSummary = false;
};

// Final native-IR cleanup after register SSA and signature rewrite have already
// consumed register summary metadata.  It only removes facts that are no longer
// referenced by the LLVM IR, so earlier analysis passes can keep using the
// richer metadata during the pipeline.
struct NativeRegisterFinalCleanupSummary {
  uint64_t FunctionsSeen = 0;
  uint64_t FunctionsWithoutRegisterResidue = 0;
  uint64_t DeadRegisterReadsRemoved = 0;
  uint64_t DeadUnknownValuesRemoved = 0;
  uint64_t RegisterGlobalsRemoved = 0;
  uint64_t HelperDeclarationsRemoved = 0;
  uint64_t ValueRangeHelpersLowered = 0;
  uint64_t VarArgUnknownHelpersLowered = 0;
  // 残留的 summary_clobber 占位（重写后还活着 = 没有通道/解析失败）就地换成
  // 同一位段的寄存器读（寄存器值表示准则：接口值 > 寄存器读 > 占位）。
  uint64_t ResidualClobbersReplaced = 0;
  // 终结指令上的 poison 改成带归因的 notdec.unknown：br/switch 条件是 poison
  // 会让整个函数 UB，ret 的返回值是 poison 会让调用点 UB。
  uint64_t PoisonControlFlowConditionsReplaced = 0;
  uint64_t PoisonReturnValuesReplaced = 0;
  uint64_t PoisonCallArgumentsReplaced = 0;
  uint64_t PoisonPhiIncomingsReplaced = 0;
  uint64_t PoisonAggregateBasesReplaced = 0;
  uint64_t FunctionMetadataCleared = 0;
  uint64_t InstructionMetadataCleared = 0;
  uint64_t RemainingRegisterAccesses = 0;
};

NativeRegisterFinalCleanupSummary runNativeRegisterFinalCleanup(
    llvm::Module &module,
    const NativeRegisterFinalCleanupOptions &options = {});

// 把终结指令上的 poison 换成带归因的 notdec.unknown：br/switch 条件是 poison
// 会让整个函数 UB，ret 的返回值是 poison 会让调用点 UB。runNativeRegisterFinalCleanup
// 内部会调一次；tool 在最后一次 InstCombine 之后还要再调一次——那次化简可能才把
// 某个 phi/select 折成 poison。
struct NativePoisonTerminatorSummary {
  uint64_t ConditionsReplaced = 0;
  uint64_t ReturnsReplaced = 0;
};

NativePoisonTerminatorSummary
replacePoisonTerminatorValues(llvm::Module &module);

// 把"有函数体的 callee"调用里的 poison 实参换成带归因的 notdec.unknown。
// 外部/间接 callee 的变参槽 poison 不动（fortune 零-unknown 门槛依赖它）。
uint64_t replacePoisonCallArguments(llvm::Module &module);

// 把 phi 的 literal poison 入边换成带归因的 notdec.unknown（占位插在对应前驱
// 块的终止符前），避免 poison 顺着 phi 流到 ret/br/store。
uint64_t replacePoisonPhiIncomings(llvm::Module &module);

// 把"insertvalue 的基座是 poison struct"这种部分构造，补齐成每个字段都有值的
// 聚合（未设置的字段用带归因的 notdec.unknown），避免 poison 漏给使用者。
uint64_t replacePoisonAggregateBases(llvm::Module &module);

// 清掉没人用的 notdec.unknown.* 占位调用。runNativeRegisterFinalCleanup 内部会
// 调一次；tool 在最后一次 InstCombine 之后还要再调一次——那次 InstCombine 可能
// 删掉某个 unknown 的最后一个使用者，而调用指令本身有副作用语义、不会被当死代码
// 删掉。
uint64_t eraseDeadUnknownValueCalls(llvm::Module &module);

// 清掉没人用的 notdec 值 helper 调用（unknown / summary_clobber /
// partial_read / reg.extract / reg.insert / vararg_unknown），并递归删除因此
// 变死的操作数链。tool 在最后一次 InstCombine 之后补一次，避免死占位留在
// 产物里、让审计计数随创建顺序漂移。
uint64_t eraseDeadNotDecValueHelperCalls(llvm::Module &module);

// 清掉没人用的 helper 声明（notdec.register.summary_* / userop 占位 /
// unknown / value-range / partial read-write）。tool 的最后一次
// InstCombine+SimplifyCFG 之后补一次：那次化简可能才删掉死块里的最后调用。
uint64_t eraseUnusedRegisterHelperDeclarations(llvm::Module &module);

// 盘点最终 IR 里剩下的 notdec.unknown.* 占位，按 !notdec.unknown.source 的
// reason/callee/register 归因（key 形如 "call_effect_mixed:FUN_17e10:R9"）。
// 只在 tool 的最后一次 InstCombine + eraseDeadUnknownValueCalls 之后调用，
// 用来回答"剩下的 unknown 到底是什么"，而不是只报一个总数。
// 带 !notdec.abi_undefined 的值不参与统计（它们是 ABI 未定义位，不是建模缺口），
// 单独由 NativeRegisterValueSourceAudit::AbiUndefinedValues 计数。
std::map<std::string, uint64_t>
countRemainingUnknownValues(llvm::Module &module);

void printNativeRegisterFinalCleanupSummary(
    const NativeRegisterFinalCleanupSummary &summary, llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
