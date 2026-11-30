#pragma once

#include <cstdint>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace notdec::bin2llvm {

// Runs before register SummarySSA.  It rewrites raw full-register loads whose
// only live use is a smaller bit range, so SummarySSA sees the real demanded
// range instead of inventing a full-width entry value.  It also narrows reads
// that are only observed through their low bits and removes dead flag
// materialization emitted by the lifter.
struct NativeRegisterPreSummaryPeepholeSummary {
  uint64_t FullRegisterLoadsSeen = 0;
  uint64_t Rewrites = 0;
  uint64_t DirectTruncRewrites = 0;
  uint64_t ShiftTruncRewrites = 0;
  uint64_t MultiUseLoadsSkipped = 0;
  // GCC 的字节 switch 跳转表：下标 c - lo 在 32 位里算、只有低字节被比较和
  // 重扩展（见 .cpp 的 narrowObservedReads）。这类 32 位读的高位没有观察者，
  // 收窄成 8 位读后 SummarySSA 才不会把它记成入口依赖。
  uint64_t ByteIndexCandidates = 0;
  uint64_t ByteIndexRewrites = 0;
  uint64_t ByteIndexSkipped = 0;
  // 提升器自己发的标志位生成（OF/SF/ZF/PF/CF）：一个 flag store 到下一次同 flag
  // 的写/调用/函数出口之前没有任何读，就是死的，连同它的计算链一起删掉
  // （见 .cpp 的 dead flag value 一段）。标志位不是编译器模式，只认这一条逻辑。
  uint64_t FlagStoresSeen = 0;
  uint64_t DeadFlagStoresRemoved = 0;
  uint64_t DeadFlagValuesRemoved = 0;
  // x86-64 的 32 位写零扩展在 p-code 里是显式生成的（`R8D = v; R8 = INT_ZEXT
  // (R8D)`），lowering 落成"partial_write → 回读 → zext → 整存"。净效果就是
  // `G = zext(v)`：写和回读之间没有观察者，可以一起删掉。
  uint64_t ZeroExtensionCollapsed = 0;
  // 8/16 位写 + 宽位运算（and/or/xor）：按"同块低位前缀写"的宽度把运算和
  // 结果写拆成互相独立的段（见 .cpp 的 splitWideBitwiseRegisterOps）。
  uint64_t BitwiseSplitCandidates = 0;
  uint64_t BitwiseSplitSites = 0;
  uint64_t BitwiseSplitSegments = 0;
  // 同块常量 `partial_write` → 子区间 `partial_read` 转发（`.cpp` 的
  // same-block constant partial read forwarding 一段）。`xor eax,eax` 的
  // 常量 0 只有折进后续 `partial_read.i24(@RAX, 8)` 之后，`and i24 0, %rcx_hi`
  // 才会在进 Summary 之前变成常量，不再把 `RCX[8:32)` 记成被使用。
  uint64_t ConstantPartialReadForwards = 0;
  uint64_t ConstantBinaryOpsFolded = 0;
  // 8 位前缀写之后的 32 位纯寄存器拷贝（`setne cl; mov ebx, ecx`）按
  // [0,k) / [k,W) 拆段（`.cpp` 的 splitNarrowWriteWideCopy）。
  uint64_t NarrowCopyCandidates = 0;
  uint64_t NarrowCopySites = 0;
  // 目标寄存器高段有读者、因而不拆的次数（拆了只会把前缀需求变成中段需求）。
  uint64_t NarrowCopyHighSegmentReadSkipped = 0;
  // 同块 `store <常量>, @REG` → `load @REG` 前递（`.cpp` 的 constant store
  // forwarding 一段）。提升器把 `repz cmpsb` 展开成
  // `store N, @RCX; %v = load @RCX; icmp eq %v, 0; br 出口/循环`，N>0 时出口
  // 分支不可行，但 Summary 没有寄存器常量传播，会把出口块的 flag load 记成
  // 入口读（hexx64 的 CF/ZF 活跃性图）。前递后由常量折叠把分支折掉。
  uint64_t ConstantStoreLoadForwards = 0;
  uint64_t ConstantBranchesFolded = 0;
  uint64_t UnreachableBlocksRemoved = 0;
};


NativeRegisterPreSummaryPeepholeSummary
runNativeRegisterPreSummaryPeephole(llvm::Module &module,
                                   bool CollapseZeroExtension = false);

void printNativeRegisterPreSummaryPeepholeSummary(
    const NativeRegisterPreSummaryPeepholeSummary &summary,
    llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
