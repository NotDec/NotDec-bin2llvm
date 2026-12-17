#pragma once

#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"

namespace notdec::bin2llvm {

enum class CalleeSavedLeafMatchKind {
  NotALeaf,
  ValidLeaf,
  InvalidLeaf,
};

struct CalleeSavedLeafMatch {
  CalleeSavedLeafMatchKind Kind = CalleeSavedLeafMatchKind::NotALeaf;
  llvm::GlobalVariable *Global = nullptr;
};

// 证明 root 的值图只来自唯一一个已证保留的 callee-saved 寄存器，并且每个
// 节点都由基例叶节点良基支撑。采用单调反向 Worklist + 展开后正向良基性
// BFS：requiredBits 只能从窄向宽（0 表示全宽）单调增长，菱形 DAG 每个
// (Value, 宽度) 状态最多展开有限次，复杂度近线性 O(|V|+|E|)。
//
// matchLeaf 对每个节点返回：
// - ValidLeaf：命中基例叶，Global 必须非空且整张图只能解析到同一个 Global；
// - InvalidLeaf：该节点不可能是保留值来源，立刻拒绝；
// - NotALeaf：按指令类型继续反向展开。
// collectFrameReachingStores 仅负责收集帧 load 的到达写，返回 false 表示
// 到达写无法完整证明（例如撞块预算）。返回的 reachingStores 可以包含重复
// StoreInst*，求解器按幂等处理。
llvm::GlobalVariable *provePreservedCalleeSavedSaveGlobal(
    llvm::Value *root,
    llvm::function_ref<CalleeSavedLeafMatch(llvm::Value *value,
                                            unsigned maxObservedBits)>
        matchLeaf,
    llvm::function_ref<bool(llvm::LoadInst &load,
                            llvm::SmallVectorImpl<llvm::StoreInst *> &out)>
        collectFrameReachingStores);

} // namespace notdec::bin2llvm
