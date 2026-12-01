#pragma once

#include <cstdint>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace notdec::bin2llvm {

// 把局部 Range SSA 的符号边界节点回放成旧的寄存器表示：
//   notdec.reg.entry   ->  @REG 的寄存器读（load / partial_read）
//   notdec.reg.call_in ->  调用前的寄存器写（load 值 -> store / partial_write）
//                          （值是纯入口值时跳过：原 IR 里就没有这条写）
//   notdec.reg.call_out->  调用后的寄存器读（load / partial_read）
//   notdec.reg.exit    ->  ret 前的寄存器写（store / partial_write）
//
// 用途：Phase 1 的语义等价验收——"局部 SSA → 回放 → 旧 register-elimination"
// 与"原始 IR → 旧 register-elimination"在同一份输入上对比接口/指标。
// 这不是生产路径的一环，只在 A/B 验证和回归里使用。
struct NativeRegisterBoundaryMaterializeSummary {
  uint64_t Entries = 0;
  uint64_t CallIns = 0;
  uint64_t CallOuts = 0;
  uint64_t Exits = 0;
  uint64_t EntryPreStoresSkipped = 0;
  uint64_t RemovedDeclarations = 0;
};

NativeRegisterBoundaryMaterializeSummary
runNativeRegisterBoundaryMaterialize(llvm::Module &module);

void printNativeRegisterBoundaryMaterializeSummary(
    const NativeRegisterBoundaryMaterializeSummary &summary,
    llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
