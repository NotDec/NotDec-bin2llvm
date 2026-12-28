#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"

#include "CalleeSavedSaveAnalysis.h"
#include "RegisterEliminationInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/intrinsics/NativeSysRegIntrinsic.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallBitVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/STLExtras.h"

#include <cstdlib>
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Local.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>

namespace notdec::bin2llvm {

namespace {

unsigned valueBitWidth(llvm::Value *value) {
  if (value == nullptr) {
    return 0;
  }
  llvm::Type *type = value->getType();
  if (type == nullptr || !type->isSized()) {
    return 0;
  }
  if (auto *integer = llvm::dyn_cast<llvm::IntegerType>(type)) {
    return integer->getBitWidth();
  }
  if (type->isIntegerTy() || type->isFloatingPointTy()) {
    return type->getScalarSizeInBits();
  }
  return 0;
}

llvm::APInt fullMaskFor(llvm::Value *value) {
  unsigned width = valueBitWidth(value);
  return width == 0 ? llvm::APInt() : llvm::APInt::getAllOnes(width);
}

llvm::APInt parseHexMask(llvm::StringRef text) {
  if (!text.consume_front("0x") || text.empty()) {
    return llvm::APInt();
  }
  unsigned width = static_cast<unsigned>(text.size()) * 4;
  if (width <= 64) {
    uint64_t value = 0;
    bool valid = true;
    for (char character : text) {
      unsigned digit = 0;
      if (character >= '0' && character <= '9') {
        digit = static_cast<unsigned>(character - '0');
      } else if (character >= 'a' && character <= 'f') {
        digit = static_cast<unsigned>(character - 'a' + 10);
      } else if (character >= 'A' && character <= 'F') {
        digit = static_cast<unsigned>(character - 'A' + 10);
      } else {
        valid = false;
        break;
      }
      value = (value << 4) | digit;
    }
    if (valid) {
      return llvm::APInt(width, value);
    }
  }
  return llvm::APInt(width, text, 16);
}

unsigned unitWidth(const RegisterUnit &unit) {
  auto *type = llvm::dyn_cast<llvm::IntegerType>(unit.Global->getValueType());
  return type == nullptr ? 0 : type->getBitWidth();
}

llvm::APInt rangeMask(unsigned width, uint64_t offset, unsigned partWidth) {
  if (width == 0 || partWidth == 0 || offset + partWidth > width) {
    return llvm::APInt(width, 0);
  }
  return llvm::APInt::getLowBitsSet(width, partWidth)
      .shl(offset)
      .zextOrTrunc(width);
}

llvm::APInt normalize(const llvm::APInt &mask, unsigned width) {
  if (width == 0) {
    return llvm::APInt();
  }
  return mask.zextOrTrunc(width);
}

// 从 bit 0 开始的标量整数 ABI 槽自然宽度包络（与
// RegisterSignatureSlots.cpp 的 naturalAbiWidth 保持一致）：位级被观察
// 集合可能是稀疏/中段子集，但接口形参通道从 bit 0 起算，槽宽必须覆盖最高
// 被观察位并圆整到 ABI 自然宽度。
unsigned naturalAbiEnvelopeWidth(unsigned activeBits, unsigned registerBits) {
  if (registerBits == 0 || activeBits == 0) {
    return 0;
  }
  if (registerBits < 8) {
    return registerBits;
  }
  for (unsigned width : {8u, 16u, 32u, 64u}) {
    if (width >= activeBits && width <= registerBits) {
      return width;
    }
  }
  return registerBits;
}

// 未逃逸 native frame 的识别。Phase 2 的未逃逸帧槽 store 不是观察点，只有
// 同帧存在被观察的 load、或该槽是某个可分析调用点的传出栈实参时，store 的
// value 才进入使用闭包。所以逃逸判定必须沿整数派生的地址链完整走到叶子：
// 只要帧地址可能交给 callee、存进内存或返回，整个函数就不能按未逃逸帧处理。
// 允许穿透常量地址派生（cast/GEP/ptrtoint/inttoptr/zext/trunc/add/sub/or），
// 只接受 load/store 的指针操作数与 native_frame.keep 作为终端使用。
bool nativeFrameEscapes(llvm::AllocaInst &frame) {
  llvm::SmallVector<llvm::Value *, 16> worklist{&frame};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    llvm::Value *value = worklist.pop_back_val();
    if (!seen.insert(value).second) {
      continue;
    }
    for (llvm::User *user : value->users()) {
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
        if (gep->getPointerOperand() != value) {
          return true;
        }
        worklist.push_back(gep);
        continue;
      }
      if (llvm::isa<llvm::ICmpInst>(user)) {
        // 比较只产生 i1，既不捕获指针，也不会经该指针写内存。
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::PtrToIntInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::ZExtInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::TruncInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
        // 只允许与常量做 add/sub/or：非常量二元运算可能把帧地址与任意值
        // 混合，无法再证明它仍是帧内偏移。
        bool constantDerived = false;
        if (binary->getOperand(0) == value) {
          constantDerived =
              llvm::isa<llvm::ConstantInt>(binary->getOperand(1));
        } else if (binary->getOperand(1) == value) {
          constantDerived =
              llvm::isa<llvm::ConstantInt>(binary->getOperand(0));
        }
        if (!constantDerived ||
            (binary->getOpcode() != llvm::Instruction::Add &&
             binary->getOpcode() != llvm::Instruction::Sub &&
             binary->getOpcode() != llvm::Instruction::Or)) {
          return true;
        }
        worklist.push_back(binary);
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->getPointerOperand() != value) {
          return true;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        // 作为 value 存进内存就是逃逸；只有 pointer 操作数是允许的终端使用。
        if (store->getPointerOperand() != value ||
            store->getValueOperand() == value) {
          return true;
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr &&
            ((callee->getName() == "notdec.register.native_frame.keep" &&
              llvm::is_contained(call->args(), value)) ||
             isNativeCallsiteSpName(callee->getName()))) {
          continue;
        }
        return true;
      }
      // ret / phi / select / call_in / 普通 call / 其他内建：一律逃逸。
      return true;
    }
  }
  return false;
}

// 逃逸帧安全低区：沿与 nativeFrameEscapes 一致的派生链追踪每个值相对
// frame 的唯一常量字节偏移。逃逸点全部有精确常量偏移、且最小逃逸偏移
// 大于 0 时，低于该下界的槽位不可能被逃逸对象正向访问，可按局部槽处理。
struct FrameEscapeInfo {
  bool Escapes = false;
  bool HasSafeLowBound = false;
  int64_t SafeLowBound = 0;
};

FrameEscapeInfo computeFrameEscapeInfo(llvm::AllocaInst &frame,
                                       const llvm::DataLayout &DL) {
  FrameEscapeInfo info;
  bool hasEscape = false;
  bool unboundedEscape = false;
  std::optional<int64_t> minEscapedOffset;

  auto recordEscape = [&](std::optional<int64_t> escapedOffset) {
    hasEscape = true;
    if (!escapedOffset) {
      unboundedEscape = true;
      return;
    }
    if (!minEscapedOffset || *escapedOffset < *minEscapedOffset) {
      minEscapedOffset = escapedOffset;
    }
  };

  // exact: 指针语义的精确偏移（GEP/Add/Sub/trunc 指针宽等保持）；
  // origin: 位操作派生值的来源帧偏移（trunc/lshr/ZExt/Or 等只降级
  // exact，来源不变）。逃逸点优先用 exact，无 exact 时用 origin；
  // 多路径冲突或非常量混合使两者分别降级，动态 GEP 使 origin 也未知。
  std::map<llvm::Value *, std::optional<int64_t>> offsetByValue;
  std::map<llvm::Value *, std::optional<int64_t>> originByValue;
  llvm::SmallVector<llvm::Value *, 16> worklist;
  offsetByValue[&frame] = 0;
  originByValue[&frame] = 0;
  worklist.push_back(&frame);

  auto enqueueDerived = [&](llvm::Value *derived,
                            std::optional<int64_t> newExact,
                            std::optional<int64_t> newOrigin) {
    auto exactIt = offsetByValue.find(derived);
    auto originIt = originByValue.find(derived);
    if (exactIt == offsetByValue.end()) {
      offsetByValue.emplace(derived, newExact);
      originByValue.emplace(derived, newOrigin);
      worklist.push_back(derived);
      return;
    }
    bool degraded = false;
    if (exactIt->second != newExact && exactIt->second.has_value()) {
      exactIt->second = std::nullopt;
      degraded = true;
    }
    if (originIt->second != newOrigin && originIt->second.has_value()) {
      originIt->second = std::nullopt;
      degraded = true;
    }
    if (degraded) {
      worklist.push_back(derived);
    }
  };

  auto addOffset = [](std::optional<int64_t> base,
                      int64_t delta) -> std::optional<int64_t> {
    if (!base) {
      return std::nullopt;
    }
    if ((delta > 0 &&
         *base > std::numeric_limits<int64_t>::max() - delta) ||
        (delta < 0 &&
         *base < std::numeric_limits<int64_t>::min() - delta)) {
      return std::nullopt;
    }
    return *base + delta;
  };

  auto constOffsetOf = [](llvm::Value *operand, int64_t &result) -> bool {
    auto *constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(operand);
    if (constant == nullptr || constant->getBitWidth() > 64) {
      return false;
    }
    result = constant->getSExtValue();
    return true;
  };

  while (!worklist.empty()) {
    llvm::Value *value = worklist.pop_back_val();
    auto offsetIt = offsetByValue.find(value);
    std::optional<int64_t> exactOffset =
        offsetIt == offsetByValue.end() ? std::nullopt : offsetIt->second;
    auto originIt = originByValue.find(value);
    std::optional<int64_t> originOffset =
        originIt == originByValue.end() ? std::nullopt : originIt->second;
    std::optional<int64_t> escapeOffset =
        exactOffset ? exactOffset : originOffset;
    for (llvm::User *user : value->users()) {
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
        if (gep->getPointerOperand() != value) {
          recordEscape(std::nullopt);
          continue;
        }
        std::optional<int64_t> newOffset;
        if (exactOffset) {
          llvm::APInt apOff(DL.getIndexSizeInBits(
                                gep->getPointerAddressSpace()),
                            0);
          if (gep->accumulateConstantOffset(DL, apOff) &&
              apOff.getBitWidth() <= 64) {
            newOffset = addOffset(exactOffset, apOff.getSExtValue());
          }
        }
        enqueueDerived(gep, newOffset, newOffset);
        continue;
      }
      if (llvm::isa<llvm::ICmpInst>(user)) {
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::PtrToIntInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::ZExtInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::TruncInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
          continue;
        }
        unsigned destBits = 0;
        if (auto *destInt =
                llvm::dyn_cast<llvm::IntegerType>(cast->getType())) {
          destBits = destInt->getBitWidth();
        }
        unsigned pointerBits = DL.getIndexSizeInBits(0);
        enqueueDerived(cast,
                       destBits == pointerBits ? exactOffset : std::nullopt,
                       originOffset);
        continue;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
        bool valueIsOp0 = binary->getOperand(0) == value;
        bool valueIsOp1 = binary->getOperand(1) == value;
        llvm::Value *other = nullptr;
        if (valueIsOp0 && !valueIsOp1) {
          other = binary->getOperand(1);
        } else if (valueIsOp1 && !valueIsOp0) {
          other = binary->getOperand(0);
        }
        int64_t constVal = 0;
        if (!constOffsetOf(other, constVal)) {
          // 同源分段的 Or 重组只保留来源，不记未知逃逸；其余非常量
          // 混合视为未知偏移逃逸。
          auto otherOriginIt =
              other != nullptr ? originByValue.find(other)
                               : originByValue.end();
          if (binary->getOpcode() == llvm::Instruction::Or &&
               otherOriginIt != originByValue.end() &&
               otherOriginIt->second.has_value() &&
               originOffset.has_value() &&
               *otherOriginIt->second == *originOffset) {
            enqueueDerived(binary, std::nullopt, originOffset);
          } else {
            recordEscape(std::nullopt);
          }
          continue;
        }
        if (binary->getOpcode() == llvm::Instruction::Add) {
          std::optional<int64_t> newExact = addOffset(exactOffset, constVal);
          enqueueDerived(binary, newExact, newExact);
        } else if (binary->getOpcode() == llvm::Instruction::Sub) {
          if (valueIsOp0 &&
              constVal != std::numeric_limits<int64_t>::min()) {
            std::optional<int64_t> newExact =
                addOffset(exactOffset, -constVal);
            enqueueDerived(binary, newExact, newExact);
          } else {
            enqueueDerived(binary, std::nullopt, std::nullopt);
          }
        } else if (binary->getOpcode() == llvm::Instruction::Or) {
          enqueueDerived(binary, std::nullopt, originOffset);
        } else if (binary->getOpcode() == llvm::Instruction::LShr ||
                   binary->getOpcode() == llvm::Instruction::Shl ||
                   binary->getOpcode() == llvm::Instruction::And) {
          // 常量移位/掩码等位切片操作本身是逃逸点，按来源偏移记录，并把
          // 来源继续传给分段派生值。
          recordEscape(escapeOffset);
          enqueueDerived(binary, std::nullopt, originOffset);
        } else {
          // 其余算术/位运算（如 Mul/UDiv/SDiv/Xor）：结果与来源帧无
          // 可靠偏移关系，按未知偏移逃逸且不传播 originOffset。
          recordEscape(std::nullopt);
          enqueueDerived(binary, std::nullopt, std::nullopt);
        }
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->getPointerOperand() != value) {
          recordEscape(std::nullopt);
        } else if (!exactOffset) {
          unboundedEscape = true;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getPointerOperand() == value &&
            store->getValueOperand() != value) {
          if (!exactOffset) {
            unboundedEscape = true;
          }
        } else {
          recordEscape(escapeOffset);
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr &&
            ((callee->getName() == "notdec.register.native_frame.keep" &&
              llvm::is_contained(call->args(), value)) ||
             isNativeCallsiteSpName(callee->getName()))) {
          continue;
        }
        if (call->getCalledOperand() == value) {
          recordEscape(std::nullopt);
        } else {
          recordEscape(escapeOffset);
        }
        continue;
      }
      if (llvm::isa<llvm::PHINode>(user) ||
          llvm::isa<llvm::SelectInst>(user) ||
          llvm::isa<llvm::FreezeInst>(user) ||
          llvm::isa<llvm::ReturnInst>(user)) {
        recordEscape(escapeOffset);
      } else {
        recordEscape(std::nullopt);
      }
    }
  }

  info.Escapes = hasEscape;
  if (hasEscape && !unboundedEscape && minEscapedOffset &&
      *minEscapedOffset > 0) {
    info.HasSafeLowBound = true;
    info.SafeLowBound = *minEscapedOffset;
  }
  return info;
}

bool nativeFrameObjectEscapes(llvm::Function &function) {
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
    if (alloca == nullptr || !alloca->hasName() ||
        !(alloca->getName().starts_with("notdec_stack.native") ||
          alloca->getName().starts_with("notdec_stack.shadow"))) {
      continue;
    }
    if (nativeFrameEscapes(*alloca)) {
      return true;
    }
  }
  return false;
}

// !notdec.register.summary 的读取端：Phase 1 pre-pass 写好的结构效应事实。
std::map<llvm::Function *, FunctionSummaryFacts>
readRegisterSummaryFacts(llvm::Module &module) {
  std::map<llvm::Function *, FunctionSummaryFacts> result;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    FunctionSummaryFacts facts;
    facts.NoReturn =
        function.hasFnAttribute(llvm::Attribute::NoReturn) ||
        function.getMetadata("notdec.register.summary.noreturn") != nullptr;
    if (llvm::MDNode *summary =
            function.getMetadata("notdec.register.summary")) {
      for (const llvm::MDOperand &operand : summary->operands()) {
        auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
        if (node == nullptr) {
          continue;
        }
        std::string name;
        SummaryRegisterFact fact;
        for (const llvm::MDOperand &field : node->operands()) {
          auto *text = llvm::dyn_cast_or_null<llvm::MDString>(field.get());
          if (text == nullptr) {
            continue;
          }
          llvm::StringRef value = text->getString();
          if (value.consume_front("name=")) {
            name = value.str();
          } else if (value.consume_front("may_use_entry_mask=")) {
            fact.MayUseEntryMask = parseHexMask(value);
            fact.RawMayUseEntryMask = fact.MayUseEntryMask;
          } else if (value.consume_front("may_be_entry_mask=")) {
            fact.MayBeEntryMask = parseHexMask(value);
          } else if (value.consume_front("may_be_defined_mask=")) {
            fact.MayBeDefinedMask = parseHexMask(value);
          } else if (value.consume_front("live_out_mask=")) {
            fact.LiveOutMask = parseHexMask(value);
          } else if (value.consume_front("may_use_entry=")) {
            fact.MayUseEntry = value == "true";
          } else if (value.consume_front("may_be_entry=")) {
            fact.MayBeEntry = value == "true";
          } else if (value.consume_front("may_be_defined=")) {
            fact.MayBeDefined = value == "true";
          } else if (value.consume_front("live_out=")) {
            fact.LiveOut = value == "true";
          }
        }
        if (!name.empty()) {
          facts.Registers[name] = std::move(fact);
        }
      }
    }
    result[&function] = std::move(facts);
  }
  return result;
}

// 找 boundary 节点所属的真实调用。同一个调用点会按 range 生成多条 call_in /
// call_out，它们是连续的：call_in 在调用前一段、call_out 在调用后一段。所以
// 要跳过同类的 boundary 调用，找到真正的那条调用。
llvm::CallBase *owningCall(llvm::CallInst &node,
                           NativeRegisterBoundaryKind kind) {
  bool forward = kind == NativeRegisterBoundaryKind::CallIn;
  llvm::Instruction *candidate =
      forward ? node.getNextNode() : node.getPrevNode();
  unsigned budget = 4096;
  while (candidate != nullptr && budget-- != 0) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(candidate);
    if (call == nullptr) {
      if (!forward && candidate->isEHPad()) {
        return nullptr;
      }
      candidate = forward ? candidate->getNextNode() : candidate->getPrevNode();
      continue;
    }
    if (parseNativeRegisterBoundary(*call).has_value()) {
      candidate = forward ? call->getNextNode() : call->getPrevNode();
      continue;
    }
    return isAnalyzableCall(*call) ? call : nullptr;
  }
  return nullptr;
}

struct CallsiteVarArgHintCounts {
  int64_t Int = -1;
  int64_t Float = -1;
};

std::optional<CallsiteVarArgHintCounts>
readCallsiteVarArgHint(const llvm::CallBase &call) {
  llvm::MDNode *node = call.getMetadata("notdec.callsite_vararg_hint");
  if (node == nullptr || node->getNumOperands() != 2) {
    return std::nullopt;
  }
  auto readCount = [&](unsigned index) -> std::optional<int64_t> {
    auto *constant = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
        node->getOperand(index).get());
    if (constant == nullptr) {
      return std::nullopt;
    }
    auto *integer =
        llvm::dyn_cast_or_null<llvm::ConstantInt>(constant->getValue());
    if (integer == nullptr) {
      return std::nullopt;
    }
    return integer->getSExtValue();
  };
  std::optional<int64_t> intCount = readCount(0);
  std::optional<int64_t> floatCount = readCount(1);
  if (!intCount || !floatCount) {
    return std::nullopt;
  }
  CallsiteVarArgHintCounts counts;
  counts.Int = *intCount;
  counts.Float = *floatCount;
  return counts;
}

bool callsiteHintIdentityMatches(const NativeCallsiteHint &hint,
                                 const llvm::CallBase &call) {
  const llvm::Function *function = call.getFunction();
  if (function == nullptr || hint.Caller != function->getName()) {
    return false;
  }
  if (!hint.Block.empty() &&
      (call.getParent() == nullptr ||
       hint.Block != call.getParent()->getName())) {
    return false;
  }
  llvm::Function *callee = call.getCalledFunction();
  if (hint.Indirect) {
    return callee == nullptr;
  }
  return callee != nullptr && !hint.Callee.empty() &&
         hint.Callee == callee->getName();
}

unsigned callsiteHintOccurrence(const NativeCallsiteHint &hint,
                                const llvm::CallBase &call) {
  unsigned occurrence = 0;
  if (call.getFunction() == nullptr) {
    return occurrence;
  }
  auto matchesBefore = [&](const llvm::Instruction &inst) {
    if (&inst == &call) {
      return false;
    }
    const auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst);
    return candidate != nullptr &&
           callsiteHintIdentityMatches(hint, *candidate);
  };
  if (!hint.Block.empty()) {
    if (call.getParent() == nullptr) {
      return occurrence;
    }
    for (const llvm::Instruction &inst : *call.getParent()) {
      if (&inst == &call) {
        break;
      }
      if (matchesBefore(inst)) {
        ++occurrence;
      }
    }
    return occurrence;
  }
  for (const llvm::BasicBlock &block : *call.getFunction()) {
    for (const llvm::Instruction &inst : block) {
      if (&inst == &call) {
        return occurrence;
      }
      if (matchesBefore(inst)) {
        ++occurrence;
      }
    }
  }
  return occurrence;
}

const NativeCallsiteHint *findCallsiteHint(
    const llvm::CallBase &call,
    llvm::ArrayRef<NativeCallsiteHint> hints) {
  for (const NativeCallsiteHint &hint : hints) {
    if (!callsiteHintIdentityMatches(hint, call)) {
      continue;
    }
    if (callsiteHintOccurrence(hint, call) == hint.Occurrence) {
      return &hint;
    }
  }
  const llvm::Function *callerFunction = call.getFunction();
  if (callerFunction != nullptr) {
    auto identityIgnoringBlock = [](const NativeCallsiteHint &hint,
                                    const llvm::CallBase &candidate) {
      const llvm::Function *function = candidate.getFunction();
      if (function == nullptr || hint.Caller != function->getName()) {
        return false;
      }
      llvm::Function *callee = candidate.getCalledFunction();
      if (hint.Indirect) {
        return callee == nullptr;
      }
      return callee != nullptr && !hint.Callee.empty() &&
             hint.Callee == callee->getName();
    };
    for (const NativeCallsiteHint &hint : hints) {
      if (hint.Block.empty() || hint.Occurrence != 0 ||
          !identityIgnoringBlock(hint, call)) {
        continue;
      }
      bool blockExists = false;
      for (const llvm::BasicBlock &block : *callerFunction) {
        if (block.getName() == hint.Block) {
          blockExists = true;
          break;
        }
      }
      if (blockExists) {
        continue;
      }
      unsigned matchingCalls = 0;
      for (const llvm::Instruction &inst : llvm::instructions(*callerFunction)) {
        const auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (candidate != nullptr && identityIgnoringBlock(hint, *candidate)) {
          ++matchingCalls;
        }
      }
      if (matchingCalls == 1) {
        return &hint;
      }
    }
  }
  return nullptr;
}

} // namespace

struct PreservedCalleeSavedGlobalCacheKey {
  llvm::Value *Value = nullptr;
  llvm::Function *Function = nullptr;
  llvm::AllocaInst *Frame = nullptr;
  bool AllowLowByteUsed = false;

  bool operator==(const PreservedCalleeSavedGlobalCacheKey &other) const {
    return Value == other.Value && Function == other.Function &&
           Frame == other.Frame &&
           AllowLowByteUsed == other.AllowLowByteUsed;
  }
};

struct PreservedCalleeSavedGlobalCacheKeyInfo
    : llvm::DenseMapInfo<PreservedCalleeSavedGlobalCacheKey> {
  using Key = PreservedCalleeSavedGlobalCacheKey;

  static Key getEmptyKey() {
    return {llvm::DenseMapInfo<llvm::Value *>::getEmptyKey(), nullptr, nullptr,
            false};
  }

  static Key getTombstoneKey() {
    return {llvm::DenseMapInfo<llvm::Value *>::getTombstoneKey(), nullptr,
            nullptr, false};
  }

  static unsigned getHashValue(const Key &key) {
    auto mix = [](uintptr_t value) {
      value ^= value >> 33;
      value *= 0xff51afd7ed558ccdULL;
      value ^= value >> 33;
      value *= 0xc4ceb9fe1a85ec53ULL;
      value ^= value >> 33;
      return value;
    };
    uintptr_t hash = mix(reinterpret_cast<uintptr_t>(key.Value));
    hash ^= mix(reinterpret_cast<uintptr_t>(key.Function)) + 0x9e3779b97f4a7c15ULL +
            (hash << 6) + (hash >> 2);
    hash ^= mix(reinterpret_cast<uintptr_t>(key.Frame)) + 0x9e3779b97f4a7c15ULL +
            (hash << 6) + (hash >> 2);
    if (key.AllowLowByteUsed) {
      hash ^= 0x517cc1b727220a95ULL;
    }
    return static_cast<unsigned>(hash ^ (hash >> 32));
  }

  static bool isEqual(const Key &left, const Key &right) {
    return left == right;
  }
};

void synthesizeDemandFactsInPlace(
    std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    llvm::Module &module, const NativeRegisterDemandSummary &demand,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

std::map<llvm::Function *, SignatureShape>
buildDemandSignatureShapesFromFacts(
    llvm::Module &module,
    const std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, bool abiForAllFunctions);

class DemandAnalyzer {
public:
  DemandAnalyzer(llvm::Module &module, const NativeRegisterDemandOptions &options)
      : Module(module), Options(options), Units(collectRegisterUnits(module)),
        Abi(collectAbiFacts(module, Units)),
        Facts(readRegisterSummaryFacts(module)) {
    if (std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(Module)) {
      Win64Abi = isX86_64Win64Abi(*abi);
    }
    Ignored = options.IgnoredRegisters;
    if (!Abi.StackPointer.empty()) {
      Ignored.insert(Abi.StackPointer);
    }
    for (auto &[global, unit] : Units) {
      (void)global;
      Widths.emplace(unit.Global, unitWidth(unit));
    }
    if (!Abi.StackPointer.empty()) {
      StackPointer =
          findNativeStackPointerGlobal(Module, Abi.StackPointer);
    }
    // 外部原型：默认内置表 + JSON + 内联覆盖（内联优先级最高）。Phase 2
    // 必须看到与 Phase 1/3 完全相同的原型集合。
    OwnedPrototypes = defaultNativeExternalPrototypes();
    if (!Options.ExternalPrototypesJsonPath.empty()) {
      std::string errorMessage;
      std::optional<NativeExternalPrototypeMap> loaded =
          loadNativeExternalPrototypesJson(Options.ExternalPrototypesJsonPath,
                                           errorMessage);
      if (loaded) {
        for (auto &[name, prototype] : *loaded) {
          OwnedPrototypes[name] = std::move(prototype);
        }
      } else {
        llvm::errs() << "warning: register-demand-analysis failed to load "
                        "external prototypes: "
                     << errorMessage << '\n';
      }
    }
    for (const auto &[name, prototype] : Options.ExternalPrototypes) {
      OwnedPrototypes[name] = prototype;
    }
    Prototypes = &OwnedPrototypes;
    // Phase 1 的未知外部固定前缀 / 间接调用逐点输入槽。外部 vararg 的
    // 初始观察条件必须和 Phase 3 的 appendVarArgTails 使用同一份 shape。
    InferredExternalShapes = readNativeExternalInputMetadata(Module);
    IndirectCallInputs = readNativeIndirectInputMetadata(Module);
    index();
    collectIndirectCallReturnHints();
    indexFrameAccesses();
  }

  NativeRegisterDemandSummary run() {
    countInstructions(beforeInstructionCount, beforeMetadataCount);
    initializeObservations();
    const uint64_t maxDemandSteps = std::max<uint64_t>(
        2000000ULL, static_cast<uint64_t>(Module.size()) * 8192ULL);
    uint64_t demandSteps = 0;
    while (!Worklist.empty()) {
      if (++demandSteps > maxDemandSteps) {
        llvm::errs()
            << "warning: register-demand-analysis exceeded worklist step "
               "limit ("
            << maxDemandSteps << "); stopping with partial facts\n";
        break;
      }
      llvm::Value *value = Worklist.front();
      Worklist.pop_front();
      InWorklist.erase(value);
      auto it = Demand.find(value);
      if (it == Demand.end()) {
        continue;
      }
      llvm::APInt bits = it->second;
      llvm::APInt hardBits;
      auto hardIt = HardDemand.find(value);
      if (hardIt != HardDemand.end()) {
        hardBits = hardIt->second;
      }
      bool processed = false;
      if (hardBits.getBitWidth() != 0 && hardBits == bits) {
        CurrentPropagationHard = true;
        processed = processValue(value, bits);
      } else if (hardBits.getBitWidth() == 0 || hardBits.isZero()) {
        CurrentPropagationHard = false;
        processed = processValue(value, bits);
      } else {
        CurrentPropagationHard = false;
        processValue(value, bits);
        CurrentPropagationHard = true;
        processed = processValue(value, hardBits);
      }
      if (processed) {
        ++DemandedValuesSeen;
      }
    }
    countInstructions(afterInstructionCount, afterMetadataCount);
    return buildSummary();
  }

private:
  struct PendingCall {
    llvm::CallBase *Call = nullptr;
    NativeRegisterBoundaryInfo Info;
  };

  struct FrameStore {
    llvm::StoreInst *Store = nullptr;
    llvm::AllocaInst *Base = nullptr;
    int64_t Offset = 0;
    uint64_t Size = 0;
  };

  struct IndexedPtrToIntUse {
    int64_t Offset = 0;
    bool ImmediateEscape = false;
    llvm::SmallVector<llvm::Instruction *, 8> ActualUses;
  };

  struct IndexedLoadAccess {
    int64_t Offset = 0;
    uint64_t Size = 0;
  };

  struct FrameAccessIndex {
    llvm::SmallVector<IndexedPtrToIntUse, 8> PtrToInts;
    llvm::SmallVector<IndexedLoadAccess, 8> Loads;
    bool HasUnresolvedLoad = false;
  };

  struct BlockReachability {
    llvm::SmallBitVector Forward;
    llvm::SmallBitVector Backward;
  };

  struct FunctionBlockReachability {
    bool Initialized = false;
    unsigned BlockCount = 0;
    llvm::DenseMap<const llvm::BasicBlock *, unsigned> BlockIds;
    llvm::DenseMap<const llvm::BasicBlock *, BlockReachability> ByAnchor;
  };

  bool isCallsiteCandidate(const llvm::CallBase &call,
                           uint64_t callsiteId) const {
    return isAnalyzableCall(call) &&
           getNativeRegisterCallsiteId(call) == callsiteId;
  }

  llvm::CallBase *callsiteForwardInBlock(llvm::CallInst &node,
                                         uint64_t callsiteId) {
    for (llvm::Instruction *cursor = node.getNextNode(); cursor != nullptr;
         cursor = cursor->getNextNode()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(cursor);
      if (call != nullptr && isCallsiteCandidate(*call, callsiteId)) {
        return call;
      }
    }
    return nullptr;
  }

  llvm::CallBase *callsiteBackwardInBlock(llvm::CallInst &node,
                                          uint64_t callsiteId) {
    for (llvm::Instruction *cursor = node.getPrevNode(); cursor != nullptr;
         cursor = cursor->getPrevNode()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(cursor);
      if (call != nullptr && isCallsiteCandidate(*call, callsiteId)) {
        return call;
      }
    }
    return nullptr;
  }

  llvm::DominatorTree &dominatorTree(llvm::Function &function) {
    auto it = Dominators.find(&function);
    if (it == Dominators.end()) {
      it = Dominators
               .emplace(&function,
                        std::make_unique<llvm::DominatorTree>(function))
               .first;
    }
    return *it->second;
  }

  // 同一次 SimplifyCFG 块克隆会留下多个同 id 调用。call_out 被搬到后继块时，
  // 只有支配它的那条调用才是来源；同 id 候选不唯一时保守地不绑定。
  llvm::CallBase *
  uniqueDominatingCallsite(llvm::CallInst &node,
                           llvm::ArrayRef<llvm::CallBase *> candidates) {
    llvm::Function *function = node.getFunction();
    if (function == nullptr) {
      return nullptr;
    }
    llvm::DominatorTree &dominator = dominatorTree(*function);
    llvm::CallBase *found = nullptr;
    for (llvm::CallBase *candidate : candidates) {
      if (candidate == nullptr || !dominator.dominates(candidate, &node)) {
        continue;
      }
      if (found != nullptr) {
        return nullptr;
      }
      found = candidate;
    }
    return found;
  }

  llvm::CallBase *ownerOf(llvm::CallInst &node,
                          const NativeRegisterBoundaryInfo &info) {
    if (info.CallsiteId != 0 && node.getFunction() != nullptr) {
      auto it = CallsiteById.find({node.getFunction(), info.CallsiteId});
      if (it != CallsiteById.end() && !it->second.empty()) {
        llvm::ArrayRef<llvm::CallBase *> candidates = it->second;
        if (candidates.size() == 1) {
          return candidates.front();
        }
        // 同一 id 出现在多个块（SimplifyCFG 块克隆）。call_in 是
        // inaccessibleMemOnly(ReadWrite) 锚点，不会跨块、跨调用移动，所以
        // 本块内向后第一条同 id 的可分析调用就是它的所属调用。
        if (info.Kind == NativeRegisterBoundaryKind::CallIn) {
          if (llvm::CallBase *owner =
                  callsiteForwardInBlock(node, info.CallsiteId)) {
            return owner;
          }
          return nullptr;
        }
        // call_out 在本块内先向前找；被下沉到后继块时再用支配关系定位。
        if (info.Kind == NativeRegisterBoundaryKind::CallOut) {
          if (llvm::CallBase *owner =
                  callsiteBackwardInBlock(node, info.CallsiteId)) {
            return owner;
          }
          return uniqueDominatingCallsite(node, candidates);
        }
        return nullptr;
      }
    }
    // 兼容没有 callsiteId 的手写/旧 IR：退回相邻指令扫描。
    return owningCall(node, info.Kind);
  }

  void index() {
    // 第一遍：按 !notdec.callsite 建 (Function*, id) -> 真实 call 索引，
    // 同时顺手建立 Callers（两者都只依赖可分析 call 本身，顺序与原独立
    // 遍历一致）。第二遍再把 call_in/call_out 与 callsite_sp 归属挂上：
    // 这要求第一遍的 CallsiteById 已完整，且两个归属表互不依赖。
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr || !isAnalyzableCall(*call)) {
          continue;
        }
        uint64_t callsiteId = getNativeRegisterCallsiteId(*call);
        if (callsiteId != 0) {
          // 同一个 id 可能有多个调用：SimplifyCFG 会克隆含调用的基本块，
          // 克隆体保留相同的 !notdec.callsite。用 vector 保留全部候选，
          // 归属时再按基本块/支配关系解析。
          CallsiteById[{&function, callsiteId}].push_back(call);
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr && !callee->isDeclaration()) {
          Callers[callee].push_back(call);
        }
      }
    }
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (call == nullptr) {
          continue;
        }
        std::optional<NativeRegisterBoundaryInfo> info =
            parseNativeRegisterBoundary(*call);
        if (info) {
          switch (info->Kind) {
          case NativeRegisterBoundaryKind::Exit:
            ExitNodes[&function].push_back(call);
            break;
          case NativeRegisterBoundaryKind::CallIn: {
            llvm::CallBase *owner = ownerOf(*call, *info);
            if (owner != nullptr) {
              CallIns[owner][RegisterRangeKey{info->Global, info->BitOffset,
                                              info->BitWidth}] = call;
            }
            break;
          }
          case NativeRegisterBoundaryKind::CallOut: {
            llvm::CallBase *owner = ownerOf(*call, *info);
            if (owner != nullptr) {
              CallOuts[owner][RegisterRangeKey{info->Global, info->BitOffset,
                                               info->BitWidth}] = call;
              ++CallOutEdgeCount;
            }
            break;
          }
          case NativeRegisterBoundaryKind::Entry:
            break;
          }
        }
        // 动态 SP 锚点归属：与 call_in 同规则——按 callsiteId 查候选，单个
        // 直接取，多个在同块内向前找第一条同 id 可分析调用。
        std::optional<std::pair<llvm::Value *, uint64_t>> spInfo =
            parseNativeCallsiteSp(*call);
        if (!spInfo) {
          continue;
        }
        llvm::CallBase *owner = nullptr;
        if (spInfo->second != 0 && call->getFunction() != nullptr) {
          auto it = CallsiteById.find({call->getFunction(), spInfo->second});
          if (it != CallsiteById.end() && !it->second.empty()) {
            if (it->second.size() == 1) {
              owner = it->second.front();
            } else {
              owner = callsiteForwardInBlock(*call, spInfo->second);
            }
          }
        }
        if (owner == nullptr && spInfo->second == 0) {
          // 无编号锚点（兼容手写 IR）：同块向后第一条可分析调用即归属。
          for (llvm::Instruction *cursor = call->getNextNode();
               cursor != nullptr; cursor = cursor->getNextNode()) {
            auto *candidate = llvm::dyn_cast<llvm::CallBase>(cursor);
            if (candidate != nullptr && isAnalyzableCall(*candidate)) {
              owner = candidate;
              break;
            }
          }
        }
        if (owner != nullptr) {
          CallsiteSpByOwner[owner] = call;
        }
      }
    }
  }

  NativeStackAddressAnalysis *stackAnalysis(llvm::Function &function) {
    if (StackPointer == nullptr) {
      return nullptr;
    }
    auto it = StackAnalyses.find(&function);
    if (it == StackAnalyses.end()) {
      it = StackAnalyses
               .emplace(&function,
                        std::make_unique<NativeStackAddressAnalysis>(
                            function, StackPointer, Abi.StackPointer))
               .first;
    }
    return it->second.get();
  }

  // 解析指针落在哪个 native frame 的常量偏移上，不判断帧是否逃逸。逃逸帧上
  // 的序言保存仍需要这个偏移来确认它没有被同帧的地址取整使用真正观察。
  std::optional<NativeStackAddress>
  frameAddress(llvm::Instruction &instruction, llvm::Value *pointer) {
    llvm::Function *function = instruction.getFunction();
    if (function == nullptr) {
      return std::nullopt;
    }
    NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
    if (analysis == nullptr) {
      return std::nullopt;
    }
    std::optional<NativeStackAddress> address =
        analysis->addressForPointer(pointer);
    if (!address || address->Kind != NativeStackAddressKind::NativeFrame) {
      return std::nullopt;
    }
    auto *base = llvm::dyn_cast_or_null<llvm::AllocaInst>(address->Base);
    if (base == nullptr) {
      return std::nullopt;
    }
    return address;
  }

  std::optional<NativeStackAddress>
  nonEscapingFrameAddress(llvm::Instruction &instruction, llvm::Value *pointer) {
    std::optional<NativeStackAddress> address =
        frameAddress(instruction, pointer);
    if (!address) {
      return std::nullopt;
    }
    auto *base = llvm::cast<llvm::AllocaInst>(address->Base);
    if (NonEscapingFrames.count(base) == 0) {
      return std::nullopt;
    }
    return address;
  }

  void collectPtrToIntActualUses(llvm::PtrToIntInst &ptrToInt,
                                 IndexedPtrToIntUse &entry) {
    constexpr unsigned kMaxDepth = 32;
    constexpr unsigned kMaxNodes = 256;
    struct WorkItem {
      llvm::Value *Value;
      unsigned Depth;
    };
    llvm::SmallPtrSet<llvm::Value *, 32> visited;
    llvm::SmallVector<WorkItem, 16> worklist;
    visited.insert(&ptrToInt);
    worklist.push_back({&ptrToInt, 0});
    unsigned nodeCount = 0;
    while (!worklist.empty()) {
      WorkItem item = worklist.pop_back_val();
      for (llvm::User *user : item.Value->users()) {
        if (++nodeCount > kMaxNodes) {
          entry.ImmediateEscape = true;
          entry.ActualUses.clear();
          return;
        }
        auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
        if (inst == nullptr) {
          entry.ImmediateEscape = true;
          entry.ActualUses.clear();
          return;
        }
        if (!visited.insert(inst).second) {
          continue;
        }
        bool penetrable = false;
        if (llvm::isa<llvm::CastInst>(inst) ||
            llvm::isa<llvm::GetElementPtrInst>(inst)) {
          penetrable = true;
        } else if (auto *binOp = llvm::dyn_cast<llvm::BinaryOperator>(inst)) {
          unsigned opcode = binOp->getOpcode();
          if (opcode == llvm::Instruction::Add ||
              opcode == llvm::Instruction::Sub ||
              opcode == llvm::Instruction::Or ||
              opcode == llvm::Instruction::And) {
            llvm::Value *other = binOp->getOperand(0) == item.Value
                                     ? binOp->getOperand(1)
                                     : binOp->getOperand(0);
            penetrable = llvm::isa<llvm::Constant>(other);
          }
        }
        if (penetrable) {
          if (item.Depth >= kMaxDepth) {
            entry.ImmediateEscape = true;
            entry.ActualUses.clear();
            return;
          }
          worklist.push_back({inst, item.Depth + 1});
        } else {
          entry.ActualUses.push_back(inst);
        }
      }
    }
  }

  void indexPtrToIntAccess(
      llvm::PtrToIntInst &ptrToInt,
      llvm::SmallPtrSetImpl<llvm::AllocaInst *> &touchedBases) {
    std::optional<NativeStackAddress> address =
        frameAddress(ptrToInt, ptrToInt.getOperand(0));
    if (!address) {
      return;
    }
    auto *base = llvm::dyn_cast_or_null<llvm::AllocaInst>(address->Base);
    if (base == nullptr) {
      return;
    }
    IndexedPtrToIntUse entry;
    entry.Offset = address->Offset;
    collectPtrToIntActualUses(ptrToInt, entry);
    FrameAccessIndexes[base].PtrToInts.push_back(std::move(entry));
    touchedBases.insert(base);
  }

  void indexLoadAccess(llvm::LoadInst &load,
                       llvm::SmallPtrSetImpl<llvm::AllocaInst *> &touchedBases) {
    std::optional<NativeStackAddress> address =
        frameAddress(load, load.getPointerOperand());
    llvm::AllocaInst *resolvedBase = nullptr;
    if (address) {
      resolvedBase = llvm::dyn_cast_or_null<llvm::AllocaInst>(address->Base);
      if (resolvedBase != nullptr) {
        uint64_t loadSize = Module.getDataLayout()
                                .getTypeStoreSize(load.getType())
                                .getFixedValue();
        FrameAccessIndexes[resolvedBase].Loads.push_back(
            IndexedLoadAccess{address->Offset, loadSize});
        touchedBases.insert(resolvedBase);
      }
    }
    llvm::Value *derived = load.getPointerOperand();
    while (true) {
      derived = derived->stripPointerCasts();
      auto *gep = llvm::dyn_cast<llvm::GEPOperator>(derived);
      if (gep == nullptr) {
        break;
      }
      derived = gep->getPointerOperand();
    }
    auto *derivedBase = llvm::dyn_cast<llvm::AllocaInst>(derived);
    if (derivedBase != nullptr && derivedBase != resolvedBase) {
      FrameAccessIndexes[derivedBase].HasUnresolvedLoad = true;
      touchedBases.insert(derivedBase);
    }
  }

  void sortPtrToIntAccessIndexes(
      const llvm::SmallPtrSetImpl<llvm::AllocaInst *> &touchedBases) {
    for (llvm::AllocaInst *base : touchedBases) {
      auto it = FrameAccessIndexes.find(base);
      if (it == FrameAccessIndexes.end()) {
        continue;
      }
      llvm::sort(it->second.PtrToInts,
                 [](const IndexedPtrToIntUse &left,
                    const IndexedPtrToIntUse &right) {
                   return left.Offset < right.Offset;
                 });
    }
  }

  void ensureFrameAccessIndex(llvm::Function &function) {
    if (!FrameAccessIndexedFunctions.insert(&function).second) {
      return;
    }
    llvm::SmallPtrSet<llvm::AllocaInst *, 8> touchedBases;
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (auto *ptrToInt = llvm::dyn_cast<llvm::PtrToIntInst>(&instruction)) {
        indexPtrToIntAccess(*ptrToInt, touchedBases);
      } else if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        indexLoadAccess(*load, touchedBases);
      }
    }
    sortPtrToIntAccessIndexes(touchedBases);
  }

  FunctionBlockReachability &
  functionBlockReachability(llvm::Function &function) {
    auto &info = BlockReachabilities[&function];
    if (!info.Initialized) {
      info.Initialized = true;
      unsigned nextId = 0;
      for (llvm::BasicBlock &block : function) {
        info.BlockIds[&block] = nextId++;
      }
      info.BlockCount = nextId;
    }
    return info;
  }

  const BlockReachability &
  anchorBlockReachability(FunctionBlockReachability &info,
                          llvm::BasicBlock *anchorBlock) {
    auto existing = info.ByAnchor.find(anchorBlock);
    if (existing != info.ByAnchor.end()) {
      return existing->second;
    }
    BlockReachability entry;
    entry.Forward.resize(info.BlockCount);
    entry.Backward.resize(info.BlockCount);
    auto anchorIdIt = info.BlockIds.find(anchorBlock);
    if (anchorIdIt != info.BlockIds.end()) {
      entry.Forward.set(anchorIdIt->second);
      entry.Backward.set(anchorIdIt->second);
      llvm::SmallVector<llvm::BasicBlock *, 32> worklist;
      worklist.push_back(anchorBlock);
      while (!worklist.empty()) {
        llvm::BasicBlock *block = worklist.pop_back_val();
        for (auto it = llvm::succ_begin(block); it != llvm::succ_end(block);
             ++it) {
          llvm::BasicBlock *succ = *it;
          auto succId = info.BlockIds.find(succ);
          if (succId == info.BlockIds.end() ||
              entry.Forward.test(succId->second)) {
            continue;
          }
          entry.Forward.set(succId->second);
          worklist.push_back(succ);
        }
      }
      worklist.clear();
      worklist.push_back(anchorBlock);
      while (!worklist.empty()) {
        llvm::BasicBlock *block = worklist.pop_back_val();
        for (auto it = llvm::pred_begin(block); it != llvm::pred_end(block);
             ++it) {
          llvm::BasicBlock *pred = *it;
          auto predId = info.BlockIds.find(pred);
          if (predId == info.BlockIds.end() ||
              entry.Backward.test(predId->second)) {
            continue;
          }
          entry.Backward.set(predId->second);
          worklist.push_back(pred);
        }
      }
    }
    auto inserted = info.ByAnchor.try_emplace(anchorBlock, std::move(entry));
    return inserted.first->second;
  }

  // anchor == nullptr 时保持全函数流不敏感语义：任意落在
  // [offset, offset+size) 内的 ptrtoint 都算逃逸。anchor != nullptr 时只
  // 当某个 ptrtoint 的实际使用点与 anchor 可能同路径共现（同块，或 CFG
  // 上任一方向可达）时才算对 anchor 的逃逸；全部实际使用点与 anchor
  // 严格互不可达（互斥分支）时，该 ptrtoint 不构成对 anchor 的逃逸。
  bool frameSlotHasPtrToIntEscape(llvm::Function &function,
                                 llvm::AllocaInst *base, int64_t offset,
                                 uint64_t size,
                                 const llvm::Instruction *anchor = nullptr) {
    ensureFrameAccessIndex(function);
    auto indexIt = FrameAccessIndexes.find(base);
    if (indexIt == FrameAccessIndexes.end()) {
      return false;
    }
    const int64_t begin = offset;
    const int64_t end = offset + static_cast<int64_t>(size);
    llvm::BasicBlock *anchorBlock = nullptr;
    if (anchor != nullptr) {
      anchorBlock = const_cast<llvm::BasicBlock *>(anchor->getParent());
    }
    FunctionBlockReachability *reachabilityInfo = nullptr;
    const BlockReachability *anchorReachability = nullptr;
    auto &candidates = indexIt->second.PtrToInts;
    auto candidateIt = std::lower_bound(
        candidates.begin(), candidates.end(), begin,
        [](const IndexedPtrToIntUse &entry, int64_t value) {
          return entry.Offset < value;
        });
    for (; candidateIt != candidates.end() && candidateIt->Offset < end;
         ++candidateIt) {
      if (anchor == nullptr || anchorBlock == nullptr) {
        return true;
      }
      if (candidateIt->ImmediateEscape) {
        return true;
      }
      if (candidateIt->ActualUses.empty()) {
        continue;
      }
      for (llvm::Instruction *useInst : candidateIt->ActualUses) {
        llvm::BasicBlock *useBlock = useInst->getParent();
        if (useBlock == nullptr || useBlock == anchorBlock) {
          return true;
        }
        if (reachabilityInfo == nullptr) {
          llvm::Function *anchorFunction = anchorBlock->getParent();
          if (anchorFunction == nullptr) {
            continue;
          }
          reachabilityInfo = &functionBlockReachability(*anchorFunction);
          anchorReachability =
              &anchorBlockReachability(*reachabilityInfo, anchorBlock);
        }
        auto useIdIt = reachabilityInfo->BlockIds.find(useBlock);
        if (useIdIt == reachabilityInfo->BlockIds.end()) {
          continue;
        }
        unsigned useId = useIdIt->second;
        if (anchorReachability->Forward.test(useId) ||
            anchorReachability->Backward.test(useId)) {
          return true;
        }
      }
    }
    return false;
  }

  // 全函数内是否存在与 [offset, offset+size) 重叠的常量偏移 load，或同 base
  // 派生但无法解析为常量偏移的 load。后者保守视为可能重读该槽；寄存器
  // spill/reload 必为常量帧偏移，与 frameSlotHasPtrToIntEscape 的判据一致
  // （Os/install FUN_b1a6 / Os/mv FUN_a11e 已核实：无来自 base 的动态
  // 偏移 load，R14 保存槽 offset 576 无任何 load）。
  bool frameSlotHasOverlappingLoad(llvm::Function &function,
                                   llvm::AllocaInst *base, int64_t offset,
                                   uint64_t size) {
    ensureFrameAccessIndex(function);
    auto indexIt = FrameAccessIndexes.find(base);
    if (indexIt == FrameAccessIndexes.end()) {
      return false;
    }
    if (indexIt->second.HasUnresolvedLoad) {
      return true;
    }
    const int64_t begin = offset;
    const int64_t end = offset + static_cast<int64_t>(size);
    for (const IndexedLoadAccess &load : indexIt->second.Loads) {
      int64_t loadBegin = load.Offset;
      int64_t loadEnd = loadBegin + static_cast<int64_t>(load.Size);
      if (loadBegin < end && begin < loadEnd) {
        return true;
      }
    }
    return false;
  }

  // 返回该值最终唯一对应的、已证保留的寄存器 GlobalVariable；无法证明、
  // 纯环无基例或混入多个不同寄存器时返回 nullptr。共享单调反向 Worklist
  // 求解器消除了 Phase 2/3 两份递归 DFS 的语义漂移与菱形 DAG 指数复杂度。
  llvm::GlobalVariable *provenPreservedCalleeSavedGlobal(
      llvm::Value *value, llvm::Function &function, llvm::AllocaInst *frame,
      bool allowLowByteUsed = false) {
    PreservedCalleeSavedGlobalCacheKey key{value, &function, frame,
                                           allowLowByteUsed};
    auto cacheIt = ProvenPreservedCalleeSavedGlobalCache.find(key);
    if (cacheIt != ProvenPreservedCalleeSavedGlobalCache.end()) {
      return cacheIt->second;
    }
    llvm::GlobalVariable *result = computeProvenPreservedCalleeSavedGlobal(
        value, function, frame, allowLowByteUsed);
    ProvenPreservedCalleeSavedGlobalCache.try_emplace(key, result);
    return result;
  }

  llvm::GlobalVariable *computeProvenPreservedCalleeSavedGlobal(
      llvm::Value *value, llvm::Function &function, llvm::AllocaInst *frame,
      bool allowLowByteUsed) {
    auto matchLeaf = [&](llvm::Value *candidate,
                         unsigned maxObservedBits) -> CalleeSavedLeafMatch {
      auto *call = llvm::dyn_cast<llvm::CallInst>(candidate);
      if (call == nullptr) {
        return {};
      }
      std::optional<NativeRegisterBoundaryInfo> boundary =
          parseNativeRegisterBoundary(*call);
      if (!boundary ||
          boundary->Kind != NativeRegisterBoundaryKind::Entry) {
        return {};
      }
      if (boundary->Global == nullptr || boundary->BitOffset != 0 ||
          boundary->BitWidth == 0) {
        return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
      }
      auto widthIt = Widths.find(boundary->Global);
      if (widthIt == Widths.end() || widthIt->second == 0 ||
          boundary->BitWidth > widthIt->second) {
        return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
      }
      auto unitIt = Units.find(boundary->Global);
      if (unitIt == Units.end() ||
          Abi.Unaffected.count(unitIt->second.Name) == 0) {
        return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
      }
      unsigned width = widthIt->second;
      unsigned effectiveBits = boundary->BitWidth;
      if (maxObservedBits > 0 && maxObservedBits < effectiveBits) {
        effectiveBits = maxObservedBits;
      }
      llvm::APInt effectiveMask =
          llvm::APInt::getLowBitsSet(width, effectiveBits);
      llvm::APInt unaffectedMask = llvm::APInt::getAllOnes(width);
      auto unaffectedIt = Abi.UnaffectedMasks.find(unitIt->second.Name);
      if (unaffectedIt != Abi.UnaffectedMasks.end() &&
          unaffectedIt->second.getBitWidth() != 0) {
        unaffectedMask = normalize(unaffectedIt->second, width);
      }
      if ((unaffectedMask & effectiveMask) != effectiveMask) {
        return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
      }
      const SummaryRegisterFact *fact = factFor(&function, boundary->Global);
      if (fact == nullptr) {
        return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
      }
      llvm::APInt rawUse = normalize(
          fact->RawMayUseEntryMask.getBitWidth() != 0
              ? fact->RawMayUseEntryMask
              : fact->MayUseEntryMask,
          width);
      llvm::APInt lowByte =
          llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
      bool lowByteUsed =
          Options.Sound ? !rawUse.isZero() : !(rawUse & lowByte).isZero();
      // allowLowByteUsed 只由 isProvenCalleeSavedFrameStore 在已确认该帧槽
      // 无重叠 load 时开启：低字节入口读存在于别处时，这条死序言保存仍不
      // 是任何观察者的来源。
      if ((lowByteUsed && !allowLowByteUsed) ||
          !(normalize(fact->MayBeDefinedMask, width) & effectiveMask).isZero()) {
        return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
      }
      return {CalleeSavedLeafMatchKind::ValidLeaf, boundary->Global};
    };
    auto collectFrameReachingStoresForValue =
        [&](llvm::LoadInst &load,
            llvm::SmallVectorImpl<llvm::StoreInst *> &out) -> bool {
      // frame==nullptr 是 EntryStackPointer fallback，其槽 Base 也是
      // nullptr；不要混同，经入口栈槽的 load 不是已证同帧重读。
      if (frame == nullptr) {
        return false;
      }
      std::optional<NativeStackAddress> address =
          frameAddress(load, load.getPointerOperand());
      if (!address || address->Base != frame) {
        return false;
      }
      uint64_t size = Module.getDataLayout()
                          .getTypeStoreSize(load.getType())
                          .getFixedValue();
      if (size == 0 ||
          frameSlotHasPtrToIntEscape(function, frame, address->Offset, size,
                                     &load)) {
        return false;
      }
      return collectReachingFrameStores(load, frame, address->Offset, size,
                                        out);
    };
    return provePreservedCalleeSavedSaveGlobal(
        value, matchLeaf, collectFrameReachingStoresForValue);
  }

  // 是否有解析到 [offset, offset+size) 的 EntryStackPointer 整数地址逃逸到
  // 该保存槽之外。常量 Add/Sub 派生与经 inttoptr 的 load/store 指针操作数
  // 不算逃逸（派生值若仍落在区间内会被单独检查）；其余任何使用（call 实参、
  // ret、phi、select、store 值操作数、非 load/store 指针等）都保守判逃逸。
  bool entryStackSlotHasEscape(llvm::Function &function,
                               const NativeStackAddressAnalysis &analysis,
                               int64_t offset, uint64_t size) {
    const int64_t end = offset + static_cast<int64_t>(size);
    for (llvm::Instruction &candidate : llvm::instructions(function)) {
      if (!candidate.getType()->isIntegerTy()) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          analysis.addressForIntegerValue(&candidate);
      if (!address ||
          address->Kind != NativeStackAddressKind::EntryStackPointer ||
          address->Offset < offset || address->Offset >= end) {
        continue;
      }
      for (llvm::User *user : candidate.users()) {
        if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
          for (llvm::User *pointerUser : intToPtr->users()) {
            if (auto *load = llvm::dyn_cast<llvm::LoadInst>(pointerUser)) {
              if (load->getPointerOperand() == intToPtr) {
                continue;
              }
            } else if (auto *store =
                           llvm::dyn_cast<llvm::StoreInst>(pointerUser)) {
              if (store->getPointerOperand() == intToPtr) {
                continue;
              }
            }
            return true;
          }
          continue;
        }
        if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
          if ((binary->getOpcode() == llvm::Instruction::Add ||
               binary->getOpcode() == llvm::Instruction::Sub) &&
              (llvm::isa<llvm::ConstantInt>(binary->getOperand(0)) ||
               llvm::isa<llvm::ConstantInt>(binary->getOperand(1)))) {
            continue;
          }
        }
        return true;
      }
    }
    return false;
  }

  // 逃逸帧上已证保留的 callee-saved 保存：值最终只来自某个 ABI Unaffected
  // 寄存器入口（允许经多跳 PHI / Select / 位拆分重组 / 同帧安全槽位的到达
  // 写），且本函数的结构效应事实表明它从不定义该入口值（只保存/恢复）。
  // 若帧内没有 ptrtoint 的常量偏移落在该 store 的字节区间内，该保存不会
  // 成为任何观察者的值来源，跳过它以免把死保存拉进入口活跃性。入口低位
  // 被别处使用（lowByteUsed）时，只有全函数没有任何重叠/未解析 load 时
  // 才允许放宽跳过。
  bool isProvenCalleeSavedFrameStore(llvm::StoreInst &store) {
    auto cacheIt = ProvenCalleeSavedFrameStoreCache.find(&store);
    if (cacheIt != ProvenCalleeSavedFrameStoreCache.end()) {
      return cacheIt->second;
    }
    bool result = computeIsProvenCalleeSavedFrameStore(store);
    ProvenCalleeSavedFrameStoreCache.try_emplace(&store, result);
    return result;
  }

  bool computeIsProvenCalleeSavedFrameStore(llvm::StoreInst &store) {
    llvm::Function *function = store.getFunction();
    if (function == nullptr) {
      return false;
    }
    std::optional<NativeStackAddress> address =
        frameAddress(store, store.getPointerOperand());
    if (!address) {
      // EntryStackPointer fallback: entry-block callee-saved saves that
      // stack-frame-rewrite never localized (e.g. leave then a second
      // prologue push below the entry RSP). Only a slot strictly below the
      // entry stack pointer, with no escape of that slot address, and a
      // strictly proven preserved entry value may be skipped.
      NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
      if (analysis == nullptr) {
        return false;
      }
      std::optional<NativeStackAddress> entryAddress =
          analysis->addressForPointer(store.getPointerOperand());
      if (!entryAddress ||
          entryAddress->Kind != NativeStackAddressKind::EntryStackPointer) {
        return false;
      }
      uint64_t entrySize = Module.getDataLayout()
                               .getTypeStoreSize(store.getValueOperand()->getType())
                               .getFixedValue();
      if (entrySize == 0 ||
          entrySize > static_cast<uint64_t>(
                          std::numeric_limits<int64_t>::max())) {
        return false;
      }
      if (entryAddress->Offset >= 0 ||
          entryAddress->Offset >
              -static_cast<int64_t>(entrySize)) {
        return false;
      }
      if (entryStackSlotHasEscape(*function, *analysis, entryAddress->Offset,
                                  entrySize)) {
        return false;
      }
      return provenPreservedCalleeSavedGlobal(
                 store.getValueOperand(), *function, /*frame=*/nullptr,
                 /*allowLowByteUsed=*/false) !=
             nullptr;
    }
    auto *base = llvm::cast<llvm::AllocaInst>(address->Base);
    uint64_t size = Module.getDataLayout()
                        .getTypeStoreSize(store.getValueOperand()->getType())
                        .getFixedValue();
    if (size == 0 ||
        frameSlotHasPtrToIntEscape(*function, base, address->Offset, size,
                                   &store)) {
      return false;
    }
    if (provenPreservedCalleeSavedGlobal(store.getValueOperand(), *function,
                                         base,
                                         /*allowLowByteUsed=*/false) !=
        nullptr) {
      return true;
    }
    // 严格判据因入口低字节被使用而拒绝时，仅当该槽没有任何重叠/未解析
    // load 时放宽：死序言保存无人重读，跳过它不会丢掉高 32 位入口观察。
    if (frameSlotHasOverlappingLoad(*function, base, address->Offset, size)) {
      return false;
    }
    return provenPreservedCalleeSavedGlobal(store.getValueOperand(), *function,
                                             base,
                                             /*allowLowByteUsed=*/true) !=
           nullptr;
  }

  // 逃逸帧安全低区局部 store：严格低于所有逃逸偏移、函数内有重叠 load，
  // 且同块其后没有可能读取未建模栈实参的调用时，才跳过全位宽初始观察。
  bool isSafeLowLocalFrameStore(llvm::StoreInst &store) {
    llvm::Function *function = store.getFunction();
    if (function == nullptr) {
      return false;
    }
    std::optional<NativeStackAddress> address =
        frameAddress(store, store.getPointerOperand());
    if (!address) {
      return false;
    }
    auto *base = llvm::cast<llvm::AllocaInst>(address->Base);
    auto boundIt = SafeLowFrameBounds.find(base);
    if (boundIt == SafeLowFrameBounds.end()) {
      return false;
    }
    uint64_t size = Module.getDataLayout()
                        .getTypeStoreSize(store.getValueOperand()->getType())
                        .getFixedValue();
    if (size == 0 || address->Offset < 0 ||
        address->Offset > boundIt->second ||
        size > static_cast<uint64_t>(boundIt->second - address->Offset)) {
      return false;
    }
    if (!frameSlotHasOverlappingLoad(*function, base, address->Offset,
                                     size)) {
      return false;
    }
    for (llvm::Instruction *cursor = store.getNextNode(); cursor != nullptr;
         cursor = cursor->getNextNode()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(cursor);
      if (call == nullptr || !isAnalyzableCall(*call)) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      // 内部变参 callee 在接口重建前只能靠 !notdec.vararg 元数据识别：
      // 只查类型 isVarArg 会漏掉已识别但尚未重类型化的内部变参，于是它
      // 溢出栈槽（overflow_arg_area）上的 store 被当成安全低区死 store，
      // 生产该值的调用（如 proper_name_lite 的返回）被误裁为 void。
      if (callee == nullptr || callee->isVarArg() ||
          isNativeVarArgFunction(*callee)) {
        return false;
      }
      if (callee->isDeclaration()) {
        const NativeExternalPrototype *prototype =
            Prototypes != nullptr ? lookupNativeExternalPrototype(
                                        *Prototypes, callee->getName())
                                  : nullptr;
        if (prototype == nullptr || prototype->VarArg) {
          return false;
        }
      }
    }
    return true;
  }

  // 逃逸帧不在 indexFrameAccesses 的常规索引里（那里的 FrameStores 只服务
  // 未逃逸帧使用闭包）。多跳 preserved 保存链需要按到达写回溯同一帧的
  // load，因此在第一次需要时只针对该 frame 惰性建索引，避免给所有逃逸帧
  // 平白增加一次全函数扫描。
  void indexFrameStoresForBase(llvm::AllocaInst *base) {
    if (base == nullptr || FrameStoresByBlock.count(base) != 0) {
      return;
    }
    auto &byBlock = FrameStoresByBlock[base];
    llvm::Function *function = base->getFunction();
    if (function == nullptr) {
      return;
    }
    NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
    if (analysis == nullptr) {
      return;
    }
    for (llvm::Instruction &instruction : llvm::instructions(*function)) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      if (store == nullptr) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          frameAddress(*store, store->getPointerOperand());
      if (!address || address->Base != base) {
        continue;
      }
      uint64_t size = Module.getDataLayout()
                          .getTypeStoreSize(store->getValueOperand()->getType())
                          .getFixedValue();
      if (size == 0) {
        continue;
      }
      FrameStore frameStore{store, base, address->Offset, size};
      FrameStores[base].push_back(frameStore);
      byBlock[store->getParent()].push_back(frameStore);
    }
    // 指令按函数/基本块/指令链顺序扫描，追加即为块内顺序，无需额外排序。
  }

  void indexFrameAccesses() {
    if (StackPointer == nullptr) {
      return;
    }
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      std::vector<llvm::AllocaInst *> frames;
      for (llvm::Instruction &instruction : llvm::instructions(function)) {
        auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
        if (alloca != nullptr && alloca->hasName() &&
            (alloca->getName().starts_with("notdec_stack.native") ||
             alloca->getName().starts_with("notdec_stack.shadow"))) {
          frames.push_back(alloca);
        }
      }
      if (frames.empty()) {
        continue;
      }
      if (nativeFrameObjectEscapes(function)) {
        // 同一函数里可能同时有逃逸帧（如 Win64 shadow 参数/保存区）和
        // 未逃逸帧（独立的 callee-saved shadow 桶）；逐帧分类，未逃逸帧
        // 仍按本地帧槽处理，不能因同函数另一帧逃逸而整体放弃。
        for (llvm::AllocaInst *frame : frames) {
          FrameEscapeInfo escapeInfo =
              computeFrameEscapeInfo(*frame, Module.getDataLayout());
          if (!escapeInfo.Escapes) {
            NonEscapingFrames.insert(frame);
            FrameBases[&function].push_back(frame);
          } else if (escapeInfo.HasSafeLowBound) {
            SafeLowFrameBounds[frame] = escapeInfo.SafeLowBound;
            FrameBases[&function].push_back(frame);
          }
        }
      } else {
        for (llvm::AllocaInst *frame : frames) {
          NonEscapingFrames.insert(frame);
          FrameBases[&function].push_back(frame);
        }
      }
      NativeStackAddressAnalysis *analysis = stackAnalysis(function);
      if (analysis == nullptr) {
        continue;
      }
      llvm::SmallPtrSet<llvm::AllocaInst *, 8> storeBases;
      auto frameBasesIt = FrameBases.find(&function);
      if (frameBasesIt != FrameBases.end()) {
        for (llvm::AllocaInst *base : frameBasesIt->second) {
          storeBases.insert(base);
          FrameStoresByBlock.try_emplace(base);
        }
      }
      llvm::SmallPtrSet<llvm::AllocaInst *, 8> touchedAccessBases;
      for (llvm::Instruction &instruction : llvm::instructions(function)) {
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
          if (storeBases.empty()) {
            continue;
          }
          std::optional<NativeStackAddress> address =
              frameAddress(instruction, store->getPointerOperand());
          if (!address) {
            continue;
          }
          auto *base = llvm::cast<llvm::AllocaInst>(address->Base);
          if (storeBases.count(base) == 0) {
            continue;
          }
          if (NonEscapingFrames.count(base) != 0) {
            NonEscapingFrameStores.insert(store);
          }
          uint64_t size = Module.getDataLayout()
                              .getTypeStoreSize(store->getValueOperand()
                                                    ->getType())
                              .getFixedValue();
          if (size == 0) {
            continue;
          }
          FrameStore frameStore{store, base, address->Offset, size};
          FrameStores[base].push_back(frameStore);
          FrameStoresByBlock[base][store->getParent()].push_back(frameStore);
          continue;
        }
        if (auto *ptrToInt =
                llvm::dyn_cast<llvm::PtrToIntInst>(&instruction)) {
          indexPtrToIntAccess(*ptrToInt, touchedAccessBases);
          continue;
        }
        // Loads themselves are handled on demand in transferInstruction();
        // here we only build the read-only frame access index.
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
          indexLoadAccess(*load, touchedAccessBases);
        }
      }
      sortPtrToIntAccessIndexes(touchedAccessBases);
      FrameAccessIndexedFunctions.insert(&function);
    }
  }

  bool frameStoreOverlaps(const FrameStore &candidate, int64_t offset,
                          uint64_t size) const {
    int64_t wantedEnd = offset + static_cast<int64_t>(size);
    int64_t candidateEnd =
        candidate.Offset + static_cast<int64_t>(candidate.Size);
    return candidate.Offset < wantedEnd && offset < candidateEnd;
  }

  bool frameStoreCovers(const FrameStore &candidate, int64_t offset,
                        uint64_t size) const {
    int64_t wantedEnd = offset + static_cast<int64_t>(size);
    int64_t candidateEnd =
        candidate.Offset + static_cast<int64_t>(candidate.Size);
    return candidate.Offset <= offset && candidateEnd >= wantedEnd;
  }

  // 有界反向 CFG 到达写收集：从 before 所在块反向扫描，沿前驱块继续，直到
  // 每条路径都被一条完全覆盖目标区间的 store 杀死。分支内的帧写入不支配
  // 合并块，但仍然是到达写，必须进入使用闭包。返回 true 表示反向遍历完整；
  // 返回 false 表示块预算耗尽后已退回“该帧全部重叠 store”，调用方若要求
  // 精确到达写（preserved 保存链）必须放弃证明。
  bool collectReachingFrameStores(llvm::Instruction &before,
                                  llvm::AllocaInst *base, int64_t offset,
                                  uint64_t size,
                                  llvm::SmallVectorImpl<llvm::StoreInst *> &out) {
    if (size == 0) {
      return true;
    }
    if (FrameStoresByBlock.count(base) == 0) {
      indexFrameStoresForBase(base);
    }
    auto baseIt = FrameStoresByBlock.find(base);
    if (baseIt == FrameStoresByBlock.end()) {
      return true;
    }
    llvm::SmallVector<llvm::BasicBlock *, 32> worklist;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visitedBlocks;
    llvm::SmallPtrSet<llvm::StoreInst *, 32> emitted;
    auto emit = [&](llvm::StoreInst *store) {
      if (store != nullptr && emitted.insert(store).second) {
        out.push_back(store);
      }
    };
    uint64_t blockBudget = 256;
    bool budgetExhausted = false;
    auto scanBlock = [&](llvm::BasicBlock *block, bool onlyBefore) {
      if (blockBudget == 0) {
        budgetExhausted = true;
        return false;
      }
      --blockBudget;
      bool killed = false;
      auto blockIt = baseIt->second.find(block);
      if (blockIt == baseIt->second.end()) {
        return false;
      }
      for (auto it = blockIt->second.rbegin(); it != blockIt->second.rend();
           ++it) {
        const FrameStore &candidate = *it;
        if (onlyBefore && !candidate.Store->comesBefore(&before)) {
          continue;
        }
        if (!frameStoreOverlaps(candidate, offset, size)) {
          continue;
        }
        emit(candidate.Store);
        if (frameStoreCovers(candidate, offset, size)) {
          killed = true;
          break;
        }
      }
      return killed;
    };
    llvm::BasicBlock *initialBlock = before.getParent();
    if (initialBlock == nullptr) {
      return true;
    }
    // 先只扫 load/store 之前的部分，判断本迭代内是否已被完全覆盖。这里不能
    // 把 initialBlock 放进 visitedBlocks：若块尾存在循环携带 store，后续沿
    // 回边回到同一块时仍需完整扫描块尾。
    if (scanBlock(initialBlock, /*onlyBefore=*/true)) {
      return true;
    }
    if (!budgetExhausted) {
      for (llvm::BasicBlock *predecessor :
           llvm::predecessors(initialBlock)) {
        worklist.push_back(predecessor);
      }
    }
    while (!worklist.empty() && !budgetExhausted) {
      llvm::BasicBlock *block = worklist.pop_back_val();
      if (block == nullptr || !visitedBlocks.insert(block).second) {
        continue;
      }
      // 前驱块（含回边回到 initialBlock 自身）按块尾完整扫描，才能看到
      // before 之后、下一轮迭代才到达的循环携带 store。
      bool killed = scanBlock(block, /*onlyBefore=*/false);
      if (budgetExhausted || killed) {
        continue;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
        worklist.push_back(predecessor);
      }
    }
    if (!budgetExhausted) {
      return true;
    }
    // 反向遍历超过块预算：不能漏掉可能到达的写，退回收集该帧所有重叠
    // store（保守 sound）。
    auto storesIt = FrameStores.find(base);
    if (storesIt == FrameStores.end()) {
      return false;
    }
    for (const FrameStore &candidate : storesIt->second) {
      if (frameStoreOverlaps(candidate, offset, size)) {
        emit(candidate.Store);
      }
    }
    return false;
  }

  // 被观察的帧 load 把使用闭包反向传播到同帧重叠 store 的 value。未逃逸帧的
  // store 不再直接作为初始观察值，避免 callee-saved 序言保存把入口寄存器拉进
  // 形参。
  // 小端下把 load 被观察位按重叠字节区间投影到 store value 的位坐标；
  // 条件不满足时返回 nullopt，调用方保守退回全宽。
  std::optional<llvm::APInt> projectFrameLoadDemandBits(
      llvm::LoadInst &load, const llvm::APInt &loadBits,
      llvm::StoreInst &store, llvm::AllocaInst *base, int64_t loadOffset,
      uint64_t loadSize) {
    const llvm::DataLayout &layout = Module.getDataLayout();
    if (!layout.isLittleEndian()) {
      return std::nullopt;
    }
    llvm::Type *loadType = load.getType();
    llvm::Value *storeVal = store.getValueOperand();
    if (llvm::dyn_cast<llvm::IntegerType>(loadType) == nullptr ||
        llvm::dyn_cast<llvm::IntegerType>(storeVal->getType()) == nullptr) {
      return std::nullopt;
    }
    unsigned storeWidth = valueBitWidth(storeVal);
    if (storeWidth == 0 ||
        loadSize > std::numeric_limits<uint64_t>::max() / 8 ||
        loadBits.getBitWidth() != loadSize * 8) {
      return std::nullopt;
    }
    uint64_t storeSize =
        layout.getTypeStoreSize(storeVal->getType()).getFixedValue();
    if (storeSize == 0 ||
        storeSize > std::numeric_limits<uint64_t>::max() / 8 ||
        storeWidth != storeSize * 8) {
      return std::nullopt;
    }
    std::optional<NativeStackAddress> storeAddress =
        frameAddress(store, store.getPointerOperand());
    if (!storeAddress || storeAddress->Base != base) {
      return std::nullopt;
    }
    __int128 loadBegin = loadOffset;
    __int128 loadEnd = loadBegin + static_cast<__int128>(loadSize);
    __int128 storeBegin = storeAddress->Offset;
    __int128 storeEnd = storeBegin + static_cast<__int128>(storeSize);
    __int128 overlapBegin = loadBegin > storeBegin ? loadBegin : storeBegin;
    __int128 overlapEnd = loadEnd < storeEnd ? loadEnd : storeEnd;
    if (overlapEnd <= overlapBegin) {
      return llvm::APInt(storeWidth, 0);
    }
    uint64_t relBeginBytes = static_cast<uint64_t>(overlapBegin - loadBegin);
    uint64_t relEndBytes = static_cast<uint64_t>(overlapEnd - loadBegin);
    uint64_t storeShiftBytes =
        static_cast<uint64_t>(overlapBegin - storeBegin);
    if (relEndBytes > std::numeric_limits<unsigned>::max() / 8 ||
        storeShiftBytes > std::numeric_limits<unsigned>::max() / 8) {
      return std::nullopt;
    }
    unsigned sliceWidth =
        static_cast<unsigned>((relEndBytes - relBeginBytes) * 8);
    unsigned storeShift = static_cast<unsigned>(storeShiftBytes * 8);
    if (sliceWidth == 0 || storeShift >= storeWidth) {
      return llvm::APInt(storeWidth, 0);
    }
    llvm::APInt slice = loadBits
                            .lshr(static_cast<unsigned>(relBeginBytes * 8))
                            .zextOrTrunc(sliceWidth);
    return slice.zextOrTrunc(storeWidth).shl(storeShift);
  }

  bool observeFrameLoad(llvm::LoadInst &load, const llvm::APInt &bits) {
    if (bits.getBitWidth() == 0 || bits.isZero()) {
      return false;
    }
    std::optional<NativeStackAddress> address =
        frameAddress(load, load.getPointerOperand());
    if (!address) {
      return false;
    }
    auto *base = llvm::cast<llvm::AllocaInst>(address->Base);
    uint64_t size =
        Module.getDataLayout().getTypeStoreSize(load.getType()).getFixedValue();
    bool eligible = NonEscapingFrames.count(base) != 0;
    if (!eligible) {
      auto boundIt = SafeLowFrameBounds.find(base);
      if (boundIt == SafeLowFrameBounds.end() || address->Offset < 0 ||
          address->Offset > boundIt->second ||
          size > static_cast<uint64_t>(boundIt->second - address->Offset)) {
        return false;
      }
    }
    if (size == 0) {
      return true;
    }
    llvm::SmallVector<llvm::StoreInst *, 8> reachingStores;
    collectReachingFrameStores(load, base, address->Offset, size,
                               reachingStores);
    for (llvm::StoreInst *store : reachingStores) {
      std::optional<llvm::APInt> projected = projectFrameLoadDemandBits(
          load, bits, *store, base, address->Offset, size);
      if (!projected) {
        enqueue(store->getValueOperand(),
                fullMaskFor(store->getValueOperand()));
      } else if (!projected->isZero()) {
        enqueue(store->getValueOperand(), *projected);
      }
    }
    return true;
  }

  // Phase 1 固化的调用点 SP 偏移（相对 notdec_stack.native）。局部 SSA 之后
  // @RSP 写已经不存在，这个 metadata 是唯一还能复原栈实参槽的证据。
  std::optional<int64_t>
  callsiteStackPointerOffset(llvm::CallBase &call) const {
    llvm::MDNode *node = call.getMetadata("notdec.callsite_sp_offset");
    if (node == nullptr || node->getNumOperands() != 1) {
      return std::nullopt;
    }
    auto *constant = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
        node->getOperand(0).get());
    if (constant == nullptr) {
      return std::nullopt;
    }
    auto *integer = llvm::dyn_cast_or_null<llvm::ConstantInt>(
        constant->getValue());
    if (integer == nullptr) {
      return std::nullopt;
    }
    return integer->getSExtValue();
  }

  std::optional<int64_t>
  callerFrameOffsetForStackSlot(llvm::CallBase &call,
                                const NativeSignatureSlot &slot) {
    llvm::Function *function = call.getFunction();
    if (function == nullptr) {
      return std::nullopt;
    }
    // 动态 SP 调用点没有可静态映射到 native frame 的偏移：绝不能回退到
    // `return delta`（那把调用点 SP 假定成 frame+0，会把无关局部变量的
    // store 误传成栈实参）。实参值由 initializeOutgoingStackArguments
    // 的动态分支按锚点 SP 仿射偏移单独播种。
    if (CallsiteSpByOwner.count(&call) != 0) {
      return std::nullopt;
    }
    int64_t delta = static_cast<int64_t>(slot.StackOffset) -
                    static_cast<int64_t>(Abi.StackShift);
    if (std::optional<int64_t> spOffset = callsiteStackPointerOffset(call)) {
      return *spOffset + delta;
    }
    NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
    if (analysis == nullptr) {
      return delta;
    }
    std::optional<NativeStackAddress> stack = analysis->stackPointerBefore(call);
    if (stack && stack->Kind == NativeStackAddressKind::NativeFrame) {
      return stack->Offset + delta;
    }
    // The rewritten frame alloca starts at the function's deepest localized
    // stack pointer; at a call point that base is the current SP.  Entry /
    // relative SP states therefore map the ABI slot directly onto the frame.
    return delta;
  }

  llvm::ArrayRef<NativeSignatureSlot>
  outgoingStackSlots(llvm::CallBase &call) {
    llvm::Function *callee = call.getCalledFunction();
    if (callee == nullptr) {
      return {};
    }
    auto cached = CalleeStackParams.find(callee);
    if (cached == CalleeStackParams.end()) {
      SignatureShape shape;
      if (!callee->isDeclaration()) {
        appendInternalStackParams(shape, *callee, Units, Abi);
      } else {
        // 声明型 callee（例如 lift 时被跳过的 FUN_de40）：没有函数体可供
        // appendInternalStackParams 收集栈形参，唯一的槽位证据是已知外部
        // 原型或 Phase 1 交接的 !notdec.external_inputs。必须与
        // externalShapeForCall 走同一条路径——只查已知原型会漏掉推断形状
        // 里的 IntegerStack 槽（如 fixed=7 的第 7 参 S 槽，size=8），调用点
        // 的窄写 store（store i32 4B 同起点写入 8B 槽）便永远不会被
        // initializeOutgoingStackArguments 入队观察，入口值（如 %R9 的低
        // 32 位）随之被丢弃。
        shape = externalShapeForCall(*callee);
      }
      std::vector<NativeSignatureSlot> stackSlots;
      for (const NativeSignatureSlot &slot : shape.Params) {
        if (slot.Kind == NativeSignatureSlotKind::IntegerStack ||
            slot.Kind == NativeSignatureSlotKind::FloatStack) {
          stackSlots.push_back(slot);
        }
      }
      cached =
          CalleeStackParams.emplace(callee, std::move(stackSlots)).first;
    }
    return cached->second;
  }

  // 仿射整数分解：剥离带常量操作数的 add/sub（最多 16 层，带溢出检查），
  // 返回 {基底值, 常量偏移}，使 base = root + constOffset。
  std::pair<llvm::Value *, int64_t> decomposeAffineInt(llvm::Value *value) {
    llvm::Value *root = value;
    int64_t offset = 0;
    for (unsigned depth = 0; depth < 16; ++depth) {
      auto *binary = llvm::dyn_cast_or_null<llvm::BinaryOperator>(root);
      if (binary == nullptr) {
        break;
      }
      auto signedConstant = [](llvm::Value *operand,
                               int64_t &result) -> bool {
        auto *constant = llvm::dyn_cast<llvm::ConstantInt>(operand);
        if (constant == nullptr || constant->getBitWidth() > 64) {
          return false;
        }
        result = constant->getSExtValue();
        return true;
      };
      int64_t constant = 0;
      if (binary->getOpcode() == llvm::Instruction::Add) {
        if (signedConstant(binary->getOperand(1), constant)) {
          if ((constant > 0 && offset > std::numeric_limits<int64_t>::max() - constant) ||
              (constant < 0 && offset < std::numeric_limits<int64_t>::min() - constant)) {
            break;
          }
          offset += constant;
          root = binary->getOperand(0);
          continue;
        }
        if (signedConstant(binary->getOperand(0), constant)) {
          if ((constant > 0 && offset > std::numeric_limits<int64_t>::max() - constant) ||
              (constant < 0 && offset < std::numeric_limits<int64_t>::min() - constant)) {
            break;
          }
          offset += constant;
          root = binary->getOperand(1);
          continue;
        }
        break;
      }
      if (binary->getOpcode() == llvm::Instruction::Sub &&
          signedConstant(binary->getOperand(1), constant)) {
        if ((constant > 0 && offset < std::numeric_limits<int64_t>::min() + constant) ||
            (constant < 0 && offset > std::numeric_limits<int64_t>::max() + constant)) {
          break;
        }
        offset -= constant;
        root = binary->getOperand(0);
        continue;
      }
      break;
    }
    return {root, offset};
  }

  // 把指针解析为相对动态 SP（spRoot + spConst）的字节偏移：穿透 pointer
  // casts、GEP 常量字节偏移与 inttoptr，整数基底经仿射分解后必须与
  // spRoot 是同一 SSA 值。
  std::optional<int64_t> resolveDynamicSpAddress(llvm::Value *pointer,
                                                  llvm::Value *spRoot,
                                                  int64_t spConst,
                                                  const llvm::DataLayout &layout) {
    if (pointer == nullptr || spRoot == nullptr) {
      return std::nullopt;
    }
    llvm::Value *current = pointer;
    int64_t gepOffset = 0;
    for (unsigned depth = 0; depth < 16; ++depth) {
      current = current->stripPointerCasts();
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(current)) {
        llvm::APInt byteOffset(
            layout.getIndexSizeInBits(gep->getPointerAddressSpace()), 0);
        if (!gep->accumulateConstantOffset(layout, byteOffset)) {
          return std::nullopt;
        }
        int64_t delta = byteOffset.getSExtValue();
        if ((delta > 0 && gepOffset > std::numeric_limits<int64_t>::max() - delta) ||
            (delta < 0 && gepOffset < std::numeric_limits<int64_t>::min() - delta)) {
          return std::nullopt;
        }
        gepOffset += delta;
        current = gep->getPointerOperand();
        continue;
      }
      if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(current)) {
        current = intToPtr->getOperand(0);
        break;
      }
      return std::nullopt;
    }
    auto [root, constOffset] = decomposeAffineInt(current);
    if (root == spRoot) {
      __int128 total =
          static_cast<__int128>(gepOffset) + constOffset - spConst;
      if (total > std::numeric_limits<int64_t>::max() ||
          total < std::numeric_limits<int64_t>::min()) {
        return std::nullopt;
      }
      return static_cast<int64_t>(total);
    }
    // 兜底：Phase 1 simplification 可能把 (sp + C) 重结合成等价仿射形
    // （如 (entry - dyn) + 8 => (entry + 8) - dyn）。按带符号叶多重集
    // 比较 addr 与 sp（spRoot + spConst）的仿射形：叶全等时二者只差
    // 常量（i64 add/sub 环上精确成立），仍是同一动态 SP 基底。
    auto affineForm = [](llvm::Value *value,
                         std::map<llvm::Value *, int64_t> &coeff,
                         __int128 &constant) -> bool {
      llvm::SmallVector<std::pair<llvm::Value *, int64_t>, 32> worklist;
      worklist.push_back({value, 1});
      unsigned budget = 64;
      while (!worklist.empty()) {
        if (budget-- == 0) {
          return false;
        }
        auto [leaf, sign] = worklist.pop_back_val();
        if (auto *constantInt = llvm::dyn_cast<llvm::ConstantInt>(leaf)) {
          if (constantInt->getBitWidth() > 64) {
            return false;
          }
          constant += static_cast<__int128>(sign) *
                      constantInt->getSExtValue();
          continue;
        }
        if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(leaf)) {
          if (binary->getOpcode() == llvm::Instruction::Add) {
            worklist.push_back({binary->getOperand(0), sign});
            worklist.push_back({binary->getOperand(1), sign});
            continue;
          }
          if (binary->getOpcode() == llvm::Instruction::Sub) {
            worklist.push_back({binary->getOperand(0), sign});
            worklist.push_back({binary->getOperand(1), -sign});
            continue;
          }
        }
        int64_t &entry = coeff[leaf];
        entry += sign;
        if (entry == 0) {
          coeff.erase(leaf);
        }
      }
      return true;
    };
    std::map<llvm::Value *, int64_t> addrCoeff;
    std::map<llvm::Value *, int64_t> spCoeff;
    __int128 addrConstant = gepOffset;
    __int128 spConstant = 0;
    if (!affineForm(current, addrCoeff, addrConstant) ||
        !affineForm(spRoot, spCoeff, spConstant)) {
      return std::nullopt;
    }
    spConstant += spConst;
    if (addrCoeff != spCoeff) {
      return std::nullopt;
    }
    __int128 total = addrConstant - spConstant;
    if (total > std::numeric_limits<int64_t>::max() ||
        total < std::numeric_limits<int64_t>::min()) {
      return std::nullopt;
    }
    return static_cast<int64_t>(total);
  }

  // 动态 SP 调用点的到达写收集：有界反向 CFG（budget=256），遇到任何
  // 中间可分析调用立即停住该路径（保守视为 clobber，绝不跨调用窃取
  // 旧 push）；解析不到 SP 仿射基底、也非 NativeFrame 的未知 RAM store
  // 同样停住该路径。
  void collectDynamicStackStoresBefore(llvm::CallBase &call,
                                       llvm::Value *spValue, int64_t delta,
                                       uint64_t size,
                                       llvm::SmallVectorImpl<llvm::StoreInst *>
                                           &out) {
    llvm::Function *function = call.getFunction();
    if (function == nullptr || spValue == nullptr || size == 0 ||
        call.getParent() == nullptr) {
      return;
    }
    const llvm::DataLayout &layout = Module.getDataLayout();
    auto [spRoot, spConst] = decomposeAffineInt(spValue);
    const int64_t wantedEnd = delta + static_cast<int64_t>(size);
    NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
    llvm::SmallPtrSet<llvm::StoreInst *, 16> emitted;
    auto emit = [&](llvm::StoreInst *store) {
      if (store != nullptr && emitted.insert(store).second) {
        out.push_back(store);
      }
    };
    enum class Path { Open, Killed, Blocked };
    uint64_t blockBudget = 256;
    bool budgetExhausted = false;
    auto scanBlock = [&](llvm::BasicBlock *block, bool onlyBefore) -> Path {
      if (blockBudget == 0) {
        budgetExhausted = true;
        return Path::Blocked;
      }
      --blockBudget;
      for (auto it = block->rbegin(); it != block->rend(); ++it) {
        llvm::Instruction &inst = *it;
        if (onlyBefore && !inst.comesBefore(&call)) {
          continue;
        }
        if (auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst)) {
          if (isAnalyzableCall(*candidate)) {
            return Path::Blocked;
          }
          continue;
        }
        auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
        if (store == nullptr) {
          continue;
        }
        uint64_t storeSize =
            layout.getTypeStoreSize(store->getValueOperand()->getType())
                .getFixedValue();
        if (storeSize == 0) {
          continue;
        }
        if (std::optional<int64_t> relative = resolveDynamicSpAddress(
                store->getPointerOperand(), spRoot, spConst, layout)) {
          int64_t begin = *relative;
          int64_t end = begin + static_cast<int64_t>(storeSize);
          if (begin < wantedEnd && delta < end) {
            emit(store);
            if (begin <= delta && end >= wantedEnd) {
              return Path::Killed;
            }
          }
          continue;
        }
        // @SP 全局本身的写不是 RAM 写，不 clobber 栈实参区。
        if (StackPointer != nullptr &&
            store->getPointerOperand()->stripPointerCasts() ==
                StackPointer) {
          continue;
        }
        if (analysis != nullptr) {
          if (std::optional<NativeStackAddress> address =
                  analysis->addressForPointer(store->getPointerOperand());
              address &&
              address->Kind == NativeStackAddressKind::NativeFrame) {
            continue;
          }
        }
        // 未知 RAM store 可能别名动态栈槽：保守停住该路径。
        return Path::Blocked;
      }
      return Path::Open;
    };
    llvm::BasicBlock *initialBlock = call.getParent();
    Path initial = scanBlock(initialBlock, /*onlyBefore=*/true);
    if (initial != Path::Open || budgetExhausted) {
      return;
    }
    llvm::SmallVector<llvm::BasicBlock *, 32> worklist;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visitedBlocks;
    for (llvm::BasicBlock *predecessor : llvm::predecessors(initialBlock)) {
      worklist.push_back(predecessor);
    }
    while (!worklist.empty() && !budgetExhausted) {
      llvm::BasicBlock *block = worklist.pop_back_val();
      if (block == nullptr || !visitedBlocks.insert(block).second) {
        continue;
      }
      if (scanBlock(block, /*onlyBefore=*/false) != Path::Open ||
          budgetExhausted) {
        continue;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
        worklist.push_back(predecessor);
      }
    }
  }

  // 内部变参 callee 的第一个溢出栈槽紧跟最后一个固定栈槽（SysV 按 8 字节
  // 对齐）；没有固定栈槽时从 Abi.StackShift 起。溢出槽不在固定栈形参枚举
  // 里，appendInternalStackParams 只收集 callee 直接读的入口栈槽。
  uint64_t firstVarArgOverflowStackOffset(llvm::CallBase &call) {
    uint64_t end = Abi.StackShift;
    // Win64 变参的第一个栈溢出槽在 32B shadow space 之后（入口 RSP+40）。
    if (Win64Abi) {
      end = std::max<uint64_t>(end, Abi.StackShift + 32);
    }
    for (const NativeSignatureSlot &slot : outgoingStackSlots(call)) {
      const uint64_t slotEnd = slot.StackOffset + slot.StackSize;
      if (slotEnd > end) {
        end = slotEnd;
      }
    }
    return (end + 7) / 8 * 8;
  }

  bool isInternalVarArgCallee(llvm::Function *callee) {
    return callee != nullptr && !callee->isDeclaration() &&
           (callee->isVarArg() || isNativeVarArgFunction(*callee));
  }

  // 以 8 字节为步长逐槽探测内部变参调用点的溢出传出区：调用点真正写过
  // 的槽才把到达 store 的 value 入队，第一跳空槽即停（传出区连续），
  // 最多探测 64 个槽。已证保留的 callee-saved 序言保存不算溢出实参。
  void initializeInternalVarArgOverflowArguments(llvm::CallBase &call) {
    if (!isInternalVarArgCallee(call.getCalledFunction())) {
      return;
    }
    llvm::Function *function = call.getFunction();
    if (function == nullptr || !isAnalyzableCall(call)) {
      return;
    }
    constexpr unsigned MaxOverflowProbes = 64;
    constexpr uint64_t OverflowSlotSize = 8;
    const uint64_t firstOffset = firstVarArgOverflowStackOffset(call);
    if (auto ownerIt = CallsiteSpByOwner.find(&call);
        ownerIt != CallsiteSpByOwner.end()) {
      std::optional<std::pair<llvm::Value *, uint64_t>> spInfo =
          parseNativeCallsiteSp(*ownerIt->second);
      if (!spInfo || spInfo->first == nullptr) {
        return;
      }
      for (unsigned probe = 0; probe < MaxOverflowProbes; ++probe) {
        const uint64_t stackOffset = firstOffset + probe * OverflowSlotSize;
        const int64_t delta = static_cast<int64_t>(stackOffset) -
                              static_cast<int64_t>(Abi.StackShift);
        llvm::SmallVector<llvm::StoreInst *, 8> reachingStores;
        collectDynamicStackStoresBefore(call, spInfo->first, delta,
                                        OverflowSlotSize, reachingStores);
        if (reachingStores.empty()) {
          break;
        }
        for (llvm::StoreInst *store : reachingStores) {
          enqueue(store->getValueOperand(),
                  fullMaskFor(store->getValueOperand()));
        }
      }
      return;
    }
    auto framesIt = FrameBases.find(function);
    if (framesIt == FrameBases.end()) {
      return;
    }
    for (unsigned probe = 0; probe < MaxOverflowProbes; ++probe) {
      NativeSignatureSlot overflowSlot;
      overflowSlot.Kind = NativeSignatureSlotKind::IntegerStack;
      overflowSlot.StackOffset = firstOffset + probe * OverflowSlotSize;
      overflowSlot.StackSize = static_cast<uint32_t>(OverflowSlotSize);
      std::optional<int64_t> frameOffset =
          callerFrameOffsetForStackSlot(call, overflowSlot);
      if (!frameOffset) {
        break;
      }
      bool found = false;
      for (llvm::AllocaInst *base : framesIt->second) {
        llvm::SmallVector<llvm::StoreInst *, 8> reachingStores;
        collectReachingFrameStores(call, base, *frameOffset, OverflowSlotSize,
                                   reachingStores);
        for (llvm::StoreInst *store : reachingStores) {
          if (isProvenCalleeSavedFrameStore(*store)) {
            continue;
          }
          enqueue(store->getValueOperand(),
                  fullMaskFor(store->getValueOperand()));
          found = true;
        }
      }
      if (!found) {
        break;
      }
    }
  }

  // 调用点的传出栈实参槽是 store 的另一类观察者：槽位在 callee 入口坐标
  // [StackOffset, StackOffset+Size) 上。按调用点的当前 SP 映射回 caller 的
  // native frame，再把最近到达 store 的 value 纳入使用闭包。
  void initializeOutgoingStackArguments(llvm::CallBase &call) {
    llvm::Function *function = call.getFunction();
    if (function == nullptr || !isAnalyzableCall(call)) {
      return;
    }
    // 动态 SP 调用点：没有静态帧映射，按锚点固化的 %sp_at_call 仿射偏移
    // 找到达 store，把其 value 纳入观察根（不跨中间可分析调用）。
    if (auto ownerIt = CallsiteSpByOwner.find(&call);
        ownerIt != CallsiteSpByOwner.end()) {
      std::optional<std::pair<llvm::Value *, uint64_t>> spInfo =
          parseNativeCallsiteSp(*ownerIt->second);
      if (!spInfo || spInfo->first == nullptr) {
        return;
      }
      for (const NativeSignatureSlot &slot : outgoingStackSlots(call)) {
        int64_t delta = static_cast<int64_t>(slot.StackOffset) -
                        static_cast<int64_t>(Abi.StackShift);
        uint64_t size = slot.StackSize;
        if (size == 0) {
          llvm::Type *type = slotType(slot);
          if (type == nullptr || !type->isSized()) {
            continue;
          }
          size = Module.getDataLayout()
                     .getTypeStoreSize(type)
                     .getFixedValue();
        }
        if (size == 0) {
          continue;
        }
        llvm::SmallVector<llvm::StoreInst *, 8> reachingStores;
        collectDynamicStackStoresBefore(call, spInfo->first, delta, size,
                                        reachingStores);
        for (llvm::StoreInst *store : reachingStores) {
          enqueue(store->getValueOperand(),
                  fullMaskFor(store->getValueOperand()));
        }
      }
      initializeInternalVarArgOverflowArguments(call);
      return;
    }
    auto framesIt = FrameBases.find(function);
    if (framesIt == FrameBases.end()) {
      return;
    }
    for (const NativeSignatureSlot &slot : outgoingStackSlots(call)) {
      std::optional<int64_t> frameOffset =
          callerFrameOffsetForStackSlot(call, slot);
      if (!frameOffset) {
        continue;
      }
      uint64_t size = slot.StackSize;
      if (size == 0) {
        llvm::Type *type = slotType(slot);
        if (type == nullptr || !type->isSized()) {
          continue;
        }
        size = Module.getDataLayout().getTypeStoreSize(type).getFixedValue();
      }
      if (size == 0) {
        continue;
      }
      for (llvm::AllocaInst *base : framesIt->second) {
        llvm::SmallVector<llvm::StoreInst *, 8> reachingStores;
        // collectReachingFrameStores 按路径反向收集到达写：只有整槽
        // 完全覆盖的 store 才杀死该路径，写到槽起点、窄于槽宽的 store
        // （如 4B `store i32` 写入 8B SysV 栈槽）同样是到达写，必须把
        // 它的 value 按自身全宽入队观察——这正是窄写传出栈实参仅限
        // 传出槽位、不放宽普通帧 load 精确宽度的路径。
        collectReachingFrameStores(call, base, *frameOffset, size,
                                   reachingStores);
        for (llvm::StoreInst *store : reachingStores) {
          enqueue(store->getValueOperand(),
                  fullMaskFor(store->getValueOperand()));
        }
      }
    }
    initializeInternalVarArgOverflowArguments(call);
  }

  void countInstructions(uint64_t &instructions, uint64_t &metadata) {
    instructions = 0;
    metadata = 0;
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::BasicBlock &block : function) {
        instructions += block.size();
      }
    }
    for (llvm::NamedMDNode &named : Module.named_metadata()) {
      (void)named;
      ++metadata;
    }
  }

  void enqueueWithHardness(llvm::Value *value, const llvm::APInt &bits,
                           bool hard) {
    if (value == nullptr || bits.getBitWidth() == 0 || bits.isZero()) {
      return;
    }
    unsigned width = valueBitWidth(value);
    if (width == 0) {
      return;
    }
    llvm::APInt trimmed = bits.zextOrTrunc(width);
    if (trimmed.isZero()) {
      return;
    }
    bool changed = false;
    auto [it, inserted] = Demand.try_emplace(value, llvm::APInt(width, 0));
    llvm::APInt merged = it->second | trimmed;
    if (inserted || merged != it->second) {
      it->second = std::move(merged);
      changed = true;
    }
    bool hardChanged = false;
    if (hard) {
      auto [hardIt, hardInserted] =
          HardDemand.try_emplace(value, llvm::APInt(width, 0));
      llvm::APInt hardMerged = hardIt->second | trimmed;
      if (hardInserted || hardMerged != hardIt->second) {
        hardIt->second = std::move(hardMerged);
        hardChanged = true;
      }
    }
    if ((changed || hardChanged) && InWorklist.insert(value).second) {
      Worklist.push_back(value);
    }
  }

  void enqueue(llvm::Value *value, const llvm::APInt &bits) {
    enqueueWithHardness(value, bits, CurrentPropagationHard);
  }

  // 配对 PHI 守卫：守卫表达式被拆成互不重叠的位段，每段来自 phiBlock 内的
  // 一个 PHI；沿某条已证明的出边，位拼装值必须与 (Const, IsEq) 相容。
  struct BitPiece {
    llvm::Value *Val = nullptr;
    unsigned BitOffset = 0;
    unsigned BitWidth = 0;
  };

  struct PhiGuardPredicate {
    llvm::SmallVector<BitPiece, 4> Pieces;
    unsigned Width = 0;
    llvm::APInt Const;
    bool IsEq = true;
  };

  // 把 zext / 无截断 shl(常量移位) / or / 零常量拼装出的整数表达式拆成
  // 叶子位段。要求位段非空、不超过 4 段、两两不交，且每段都落在
  // [baseOffset, baseOffset+totalWidth) 的相对区间内（递归中以绝对偏移计）。
  bool decomposeBitAssembly(llvm::Value *v, unsigned baseOffset,
                            unsigned totalWidth,
                            llvm::SmallVectorImpl<BitPiece> &pieces) {
    pieces.clear();
    if (v == nullptr || totalWidth == 0) {
      return false;
    }
    std::function<bool(llvm::Value *, unsigned, unsigned)> rec =
        [&](llvm::Value *value, unsigned offset, unsigned depth) -> bool {
      if (value == nullptr || depth > 16 || pieces.size() > 4) {
        return false;
      }
      if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
        if (constant->isZero()) {
          return true;
        }
        unsigned width = valueBitWidth(value);
        if (width == 0 || offset + width > totalWidth) {
          return false;
        }
        pieces.push_back(BitPiece{value, offset, width});
        return true;
      }
      if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
        return rec(zext->getOperand(0), offset, depth + 1);
      }
      if (auto *inst = llvm::dyn_cast<llvm::Instruction>(value)) {
        if (inst->getOpcode() == llvm::Instruction::Shl) {
          auto *shiftConst =
              llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(1));
          if (shiftConst == nullptr) {
            return false;
          }
          uint64_t amount64 = shiftConst->getLimitedValue();
          if (amount64 > totalWidth) {
            return false;
          }
          unsigned shift = static_cast<unsigned>(amount64);
          llvm::Value *lhs = inst->getOperand(0);
          unsigned effectiveWidth = valueBitWidth(lhs);
          if (auto *lhsZExt = llvm::dyn_cast<llvm::ZExtInst>(lhs)) {
            effectiveWidth = valueBitWidth(lhsZExt->getOperand(0));
          }
          if (effectiveWidth == 0 ||
              offset + shift + effectiveWidth > totalWidth) {
            return false;
          }
          // 无截断：有效位必须落在 shl 结果宽度内（lhs 为 zext 时按其
          // 源操作数宽度计），且落在 [0, totalWidth) 内。非 zext 的 lhs
          // 结果宽度等于 lhs 宽度，故只接受 shift==0 的平凡情形。
          if (shift + effectiveWidth > valueBitWidth(value)) {
            return false;
          }
          return rec(lhs, offset + shift, depth + 1);
        }
        if (inst->getOpcode() == llvm::Instruction::Or) {
          return rec(inst->getOperand(0), offset, depth + 1) &&
                 rec(inst->getOperand(1), offset, depth + 1);
        }
      }
      unsigned width = valueBitWidth(value);
      if (width == 0 || offset + width > totalWidth) {
        return false;
      }
      pieces.push_back(BitPiece{value, offset, width});
      return true;
    };
    if (!rec(v, baseOffset, 0) || pieces.empty() || pieces.size() > 4) {
      pieces.clear();
      return false;
    }
    llvm::SmallVector<BitPiece, 4> sorted(pieces.begin(), pieces.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const BitPiece &a, const BitPiece &b) {
                return a.BitOffset < b.BitOffset;
              });
    for (unsigned i = 1; i < sorted.size(); ++i) {
      if (sorted[i].BitOffset <
          sorted[i - 1].BitOffset + sorted[i - 1].BitWidth) {
        pieces.clear();
        return false;
      }
    }
    return true;
  }

  // 从条件分支的一条出边提取守卫谓词：直接 i1 PHI 条件，或
  // icmp eq/ne <由 phiBlock 内 PHI 位拼装的 expr>, C。
  bool extractPhiGuard(llvm::BranchInst *condBr, unsigned succIdx,
                       llvm::BasicBlock *phiBlock, PhiGuardPredicate &out) {
    if (condBr == nullptr || !condBr->isConditional() || succIdx > 1 ||
        condBr->getSuccessor(0) == condBr->getSuccessor(1)) {
      return false;
    }
    bool expected = succIdx == 0;
    llvm::Value *condition = condBr->getCondition();
    if (auto *condPhi = llvm::dyn_cast<llvm::PHINode>(condition)) {
      if (condPhi->getParent() != phiBlock ||
          !condPhi->getType()->isIntegerTy(1)) {
        return false;
      }
      out.Pieces.clear();
      out.Pieces.push_back(BitPiece{condPhi, 0, 1});
      out.Width = 1;
      out.Const = llvm::APInt(1, expected ? 1 : 0);
      out.IsEq = true;
      return true;
    }
    auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(condition);
    if (cmp == nullptr ||
        (cmp->getPredicate() != llvm::ICmpInst::ICMP_EQ &&
         cmp->getPredicate() != llvm::ICmpInst::ICMP_NE)) {
      return false;
    }
    llvm::ConstantInt *constant = nullptr;
    llvm::Value *expr = nullptr;
    if (auto *c0 = llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(0))) {
      constant = c0;
      expr = cmp->getOperand(1);
    } else if (auto *c1 =
                   llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(1))) {
      constant = c1;
      expr = cmp->getOperand(0);
    } else {
      return false;
    }
    if (!expr->getType()->isIntegerTy()) {
      return false;
    }
    unsigned width = expr->getType()->getIntegerBitWidth();
    if (width == 0) {
      return false;
    }
    llvm::SmallVector<BitPiece, 4> pieces;
    if (!decomposeBitAssembly(expr, 0, width, pieces)) {
      return false;
    }
    for (const BitPiece &piece : pieces) {
      auto *piecePhi = llvm::dyn_cast<llvm::PHINode>(piece.Val);
      if (piecePhi == nullptr || piecePhi->getParent() != phiBlock) {
        return false;
      }
    }
    out.Pieces = pieces;
    out.Width = width;
    out.Const = constant->getValue().zextOrTrunc(width);
    out.IsEq =
        (cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ) == expected;
    return true;
  }

  // piece PHI 与目标 PHI 的入边块是否可逐边对应：下标一致，或目标 PHI
  // 入边块唯一且全部出现在 piece PHI 中。
  bool guardPieceMatchesPhi(llvm::PHINode *piecePhi, llvm::PHINode *phi) {
    if (piecePhi == nullptr || phi == nullptr) {
      return false;
    }
    if (piecePhi == phi) {
      return true;
    }
    if (piecePhi->getParent() != phi->getParent()) {
      return false;
    }
    unsigned num = phi->getNumIncomingValues();
    if (piecePhi->getNumIncomingValues() == num) {
      bool same = true;
      for (unsigned i = 0; i < num; ++i) {
        if (piecePhi->getIncomingBlock(i) != phi->getIncomingBlock(i)) {
          same = false;
          break;
        }
      }
      if (same) {
        return true;
      }
    }
    for (unsigned i = 0; i < num; ++i) {
      for (unsigned j = i + 1; j < num; ++j) {
        if (phi->getIncomingBlock(i) == phi->getIncomingBlock(j)) {
          return false;
        }
      }
    }
    for (unsigned i = 0; i < num; ++i) {
      bool present = false;
      for (unsigned j = 0; j < piecePhi->getNumIncomingValues(); ++j) {
        if (piecePhi->getIncomingBlock(j) == phi->getIncomingBlock(i)) {
          present = true;
          break;
        }
      }
      if (!present) {
        return false;
      }
    }
    return true;
  }

  llvm::Value *guardPieceIncomingValue(llvm::PHINode *piecePhi,
                                       llvm::PHINode *phi, unsigned index) {
    if (piecePhi == phi) {
      return phi->getIncomingValue(index);
    }
    if (piecePhi->getNumIncomingValues() == phi->getNumIncomingValues()) {
      bool same = true;
      for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
        if (piecePhi->getIncomingBlock(i) != phi->getIncomingBlock(i)) {
          same = false;
          break;
        }
      }
      if (same) {
        return piecePhi->getIncomingValue(index);
      }
    }
    return piecePhi->getIncomingValueForBlock(phi->getIncomingBlock(index));
  }

  // 在 predBB -> phiBlock 边上证明 v 恒等于某个常量：predBB 终结符的
  // icmp eq/ne 蕴含 v == K，或 switch 的唯一 case K 命中 phiBlock。
  std::optional<llvm::APInt> provenConstantOnPhiEdge(llvm::Value *v,
                                                     llvm::BasicBlock *predBB,
                                                     llvm::BasicBlock *phiBlock) {
    if (v == nullptr || predBB == nullptr ||
        predBB->getTerminator() == nullptr) {
      return std::nullopt;
    }
    unsigned width = valueBitWidth(v);
    if (width == 0) {
      return std::nullopt;
    }
    llvm::Instruction *term = predBB->getTerminator();
    if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(term)) {
      if (!branch->isConditional() ||
          branch->getSuccessor(0) == branch->getSuccessor(1)) {
        return std::nullopt;
      }
      unsigned succIdx = 0;
      if (branch->getSuccessor(0) == phiBlock) {
        succIdx = 0;
      } else if (branch->getSuccessor(1) == phiBlock) {
        succIdx = 1;
      } else {
        return std::nullopt;
      }
      auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
      if (cmp == nullptr ||
          (cmp->getPredicate() != llvm::ICmpInst::ICMP_EQ &&
           cmp->getPredicate() != llvm::ICmpInst::ICMP_NE)) {
        return std::nullopt;
      }
      llvm::ConstantInt *constant = nullptr;
      llvm::Value *expr = nullptr;
      if (auto *c0 = llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(0))) {
        constant = c0;
        expr = cmp->getOperand(1);
      } else if (auto *c1 =
                     llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(1))) {
        constant = c1;
        expr = cmp->getOperand(0);
      } else {
        return std::nullopt;
      }
      if (expr != v) {
        return std::nullopt;
      }
      bool isEq = (cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ) ==
                  (succIdx == 0);
      if (!isEq) {
        return std::nullopt;
      }
      return constant->getValue().zextOrTrunc(width);
    }
    if (auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(term)) {
      if (switchInst->getCondition() != v ||
          phiBlock == switchInst->getDefaultDest()) {
        return std::nullopt;
      }
      std::optional<llvm::APInt> found;
      unsigned hits = 0;
      for (auto caseHandle : switchInst->cases()) {
        if (caseHandle.getCaseSuccessor() == phiBlock) {
          ++hits;
          found = caseHandle.getCaseValue()->getValue();
        }
      }
      if (hits != 1 || !found.has_value()) {
        return std::nullopt;
      }
      return found->zextOrTrunc(width);
    }
    return std::nullopt;
  }

  // 用 guard 剪枝 phi 的入边：与 guard 矛盾的入边被剪掉；同步自环边（phi
  // 与每个 guard piece 都自环）暂不取舍，仅当至少剪掉一条非自环边时才
  // 生效，此时只对 kept 入边 enqueue 并直接返回，绝不污染 phi 本身。
  bool tryPrunePhiWithGuard(llvm::PHINode *phi, const llvm::APInt &bits,
                            const PhiGuardPredicate &guard) {
    llvm::BasicBlock *phiBlock = phi->getParent();
    llvm::SmallVector<llvm::Value *, 4> kept;
    bool pruned = false;
    for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
      llvm::BasicBlock *predBB = phi->getIncomingBlock(i);
      llvm::Value *incoming = phi->getIncomingValue(i);
      bool syncSelfLoop = incoming == phi;
      if (syncSelfLoop) {
        for (const BitPiece &piece : guard.Pieces) {
          auto *piecePhi = llvm::cast<llvm::PHINode>(piece.Val);
          if (guardPieceIncomingValue(piecePhi, phi, i) != piecePhi) {
            syncSelfLoop = false;
            break;
          }
        }
      }
      if (syncSelfLoop) {
        continue;
      }
      bool contradicts = false;
      // 方式 A：逐 piece 求值（常量入边，或前驱终结符蕴含的常量）。
      {
        bool allKnown = !guard.Pieces.empty();
        llvm::APInt assembled(guard.Width, 0);
        for (const BitPiece &piece : guard.Pieces) {
          auto *piecePhi = llvm::cast<llvm::PHINode>(piece.Val);
          llvm::Value *pieceIncoming =
              guardPieceIncomingValue(piecePhi, phi, i);
          std::optional<llvm::APInt> known;
          if (auto *constant =
                  llvm::dyn_cast<llvm::ConstantInt>(pieceIncoming)) {
            known = constant->getValue().zextOrTrunc(piece.BitWidth);
          } else if (std::optional<llvm::APInt> proven =
                         provenConstantOnPhiEdge(pieceIncoming, predBB,
                                                 phiBlock)) {
            known = proven->zextOrTrunc(piece.BitWidth);
          }
          if (!known.has_value()) {
            allKnown = false;
            break;
          }
          assembled |=
              known->zextOrTrunc(guard.Width).shl(piece.BitOffset);
        }
        if (allKnown &&
            ((guard.IsEq && assembled != guard.Const) ||
             (!guard.IsEq && assembled == guard.Const))) {
          contradicts = true;
        }
      }
      // 方式 B：前驱终结符的整式位拼装与本边 piece 入边完全一致时比较。
      if (!contradicts && predBB != nullptr &&
          predBB->getTerminator() != nullptr) {
        if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(
                predBB->getTerminator())) {
          if (branch->isConditional() &&
              branch->getSuccessor(0) != branch->getSuccessor(1)) {
            unsigned succIdx = 0;
            bool onEdge = false;
            if (branch->getSuccessor(0) == phiBlock) {
              succIdx = 0;
              onEdge = true;
            } else if (branch->getSuccessor(1) == phiBlock) {
              succIdx = 1;
              onEdge = true;
            }
            auto *cmp =
                onEdge ? llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition())
                       : nullptr;
            if (cmp != nullptr &&
                (cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ ||
                 cmp->getPredicate() == llvm::ICmpInst::ICMP_NE)) {
              llvm::ConstantInt *constant = nullptr;
              llvm::Value *predExpr = nullptr;
              if (auto *c0 =
                      llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(0))) {
                constant = c0;
                predExpr = cmp->getOperand(1);
              } else if (auto *c1 = llvm::dyn_cast<llvm::ConstantInt>(
                             cmp->getOperand(1))) {
                constant = c1;
                predExpr = cmp->getOperand(0);
              }
              if (constant != nullptr && predExpr != nullptr &&
                  valueBitWidth(predExpr) == guard.Width) {
                llvm::SmallVector<BitPiece, 4> predPieces;
                if (decomposeBitAssembly(predExpr, 0, guard.Width,
                                         predPieces)) {
                  llvm::SmallVector<BitPiece, 4> edgePieces;
                  bool possible = true;
                  for (const BitPiece &piece : guard.Pieces) {
                    auto *piecePhi = llvm::cast<llvm::PHINode>(piece.Val);
                    llvm::Value *pieceIncoming =
                        guardPieceIncomingValue(piecePhi, phi, i);
                    if (auto *constantIncoming = llvm::dyn_cast<
                            llvm::ConstantInt>(pieceIncoming)) {
                      if (!constantIncoming->isZero()) {
                        possible = false;
                        break;
                      }
                      continue;
                    }
                    edgePieces.push_back(BitPiece{pieceIncoming,
                                                  piece.BitOffset,
                                                  piece.BitWidth});
                  }
                  if (possible &&
                      edgePieces.size() == predPieces.size()) {
                    auto lessPiece = [](const BitPiece &a,
                                        const BitPiece &b) {
                      if (a.BitOffset != b.BitOffset) {
                        return a.BitOffset < b.BitOffset;
                      }
                      if (a.BitWidth != b.BitWidth) {
                        return a.BitWidth < b.BitWidth;
                      }
                      return reinterpret_cast<uintptr_t>(a.Val) <
                             reinterpret_cast<uintptr_t>(b.Val);
                    };
                    std::sort(edgePieces.begin(), edgePieces.end(), lessPiece);
                    std::sort(predPieces.begin(), predPieces.end(), lessPiece);
                    bool matches = true;
                    for (unsigned k = 0; k < edgePieces.size(); ++k) {
                      if (edgePieces[k].Val != predPieces[k].Val ||
                          edgePieces[k].BitOffset !=
                              predPieces[k].BitOffset ||
                          edgePieces[k].BitWidth != predPieces[k].BitWidth) {
                        matches = false;
                        break;
                      }
                    }
                    if (matches) {
                      bool predIsEq =
                          (cmp->getPredicate() ==
                           llvm::ICmpInst::ICMP_EQ) ==
                          (succIdx == 0);
                      llvm::APInt pC =
                          constant->getValue().zextOrTrunc(guard.Width);
                      if ((predIsEq && guard.IsEq && pC != guard.Const) ||
                          (predIsEq && !guard.IsEq && pC == guard.Const) ||
                          (!predIsEq && guard.IsEq && pC == guard.Const)) {
                        contradicts = true;
                      }
                    }
                  }
                }
              }
            }
          }
        }
      }
      if (contradicts) {
        pruned = true;
        continue;
      }
      kept.push_back(incoming);
    }
    if (pruned) {
      for (llvm::Value *incoming : kept) {
        enqueue(incoming, bits);
      }
      return true;
    }
    return false;
  }

  // 配对 PHI 守卫剪枝统一入口：phiEdgeSuccBB 非空表示 operand 来自某个
  // PHI 入边，useBB 是该入边的 predBB，phiEdgeSuccBB 是 PHI 块；为空表示
  // operand 被 useBB 内的普通指令使用。未命中时退回 enqueue 保守语义。
  void enqueueAtUseSite(llvm::BasicBlock *useBB,
                        llvm::BasicBlock *phiEdgeSuccBB, llvm::Value *operand,
                        const llvm::APInt &bits) {
    auto *phi =
        operand != nullptr ? llvm::dyn_cast<llvm::PHINode>(operand) : nullptr;
    if (phi == nullptr || phi->getNumIncomingValues() < 2 ||
        useBB == nullptr) {
      enqueue(operand, bits);
      return;
    }
    llvm::BasicBlock *phiBlock = phi->getParent();
    llvm::Function *function =
        phiBlock != nullptr ? phiBlock->getParent() : nullptr;
    if (phiBlock == nullptr || function == nullptr ||
        useBB->getParent() != function) {
      enqueue(operand, bits);
      return;
    }
    unsigned width = valueBitWidth(phi);
    if (width == 0) {
      enqueue(operand, bits);
      return;
    }
  llvm::APInt trimmed = bits.zextOrTrunc(width);
  auto demandIt = Demand.find(phi);
  bool alreadyDemanded =
      demandIt != Demand.end() && (demandIt->second & trimmed) == trimmed;
  if (alreadyDemanded && CurrentPropagationHard) {
    auto hardIt = HardDemand.find(phi);
    alreadyDemanded =
        hardIt != HardDemand.end() &&
        (hardIt->second & trimmed) == trimmed;
  }
  if (alreadyDemanded) {
    enqueue(operand, bits);
    return;
  }
    llvm::DominatorTree &tree = dominatorTree(*function);
    if (!tree.isReachableFromEntry(phiBlock) ||
        !tree.isReachableFromEntry(useBB) ||
        !tree.dominates(phiBlock, useBB)) {
      enqueue(operand, bits);
      return;
    }
    auto tryGuard = [&](llvm::BranchInst *condBr, unsigned succIdx) -> bool {
      PhiGuardPredicate guard;
      if (!extractPhiGuard(condBr, succIdx, phiBlock, guard)) {
        return false;
      }
      for (const BitPiece &piece : guard.Pieces) {
        auto *piecePhi = llvm::dyn_cast<llvm::PHINode>(piece.Val);
        if (piecePhi == nullptr || !guardPieceMatchesPhi(piecePhi, phi)) {
          return false;
        }
      }
      return tryPrunePhiWithGuard(phi, bits, guard);
    };
    // PHI 入边：先看 predBB 自身终结符是否直接以 phiEdgeSuccBB 为出边。
    if (phiEdgeSuccBB != nullptr && phiEdgeSuccBB != phiBlock &&
        useBB->getTerminator() != nullptr) {
      if (auto *condBr =
              llvm::dyn_cast<llvm::BranchInst>(useBB->getTerminator())) {
        if (condBr->isConditional() &&
            condBr->getSuccessor(0) != condBr->getSuccessor(1)) {
          for (unsigned succIdx = 0; succIdx < 2; ++succIdx) {
            if (condBr->getSuccessor(succIdx) == phiEdgeSuccBB &&
                tryGuard(condBr, succIdx)) {
              return;
            }
          }
        }
      }
    }
    // 沿支配树从 useBB 向上遍历到 phiBlock，寻找支配 useBB 的守卫出边。
    const llvm::DomTreeNode *node = tree.getNode(useBB);
    for (unsigned depth = 0; depth < 32 && node != nullptr; ++depth) {
      if (node->getBlock() == phiBlock) {
        break;
      }
      const llvm::DomTreeNode *idomNode = node->getIDom();
      if (idomNode == nullptr) {
        break;
      }
      llvm::BasicBlock *brBlock = idomNode->getBlock();
      llvm::BasicBlock *target = node->getBlock();
      if (target != phiBlock && brBlock != nullptr &&
          brBlock->getTerminator() != nullptr) {
        if (auto *condBr =
                llvm::dyn_cast<llvm::BranchInst>(brBlock->getTerminator())) {
          if (condBr->isConditional() &&
              condBr->getSuccessor(0) != condBr->getSuccessor(1)) {
            unsigned succIdx = 0;
            bool onEdge = false;
            if (condBr->getSuccessor(0) == target) {
              succIdx = 0;
              onEdge = true;
            } else if (condBr->getSuccessor(1) == target) {
              succIdx = 1;
              onEdge = true;
            }
            if (onEdge &&
                tree.dominates(llvm::BasicBlockEdge(brBlock, target),
                                useBB) &&
                tryGuard(condBr, succIdx)) {
              return;
            }
          }
        }
      }
      node = idomNode;
    }
    enqueue(operand, bits);
  }

  void enqueueAtUser(llvm::Instruction &user, llvm::Value *operand,
                     const llvm::APInt &bits) {
    if (user.getParent() != nullptr) {
      enqueueAtUseSite(user.getParent(), nullptr, operand, bits);
      return;
    }
    enqueue(operand, bits);
  }

  void enqueueAtPhiEdge(llvm::PHINode *phi, unsigned incomingIndex,
                        const llvm::APInt &bits) {
    if (phi == nullptr || incomingIndex >= phi->getNumIncomingValues()) {
      return;
    }
    enqueueAtUseSite(phi->getIncomingBlock(incomingIndex), phi->getParent(),
                     phi->getIncomingValue(incomingIndex), bits);
  }

  llvm::APInt demandOf(llvm::Value *value) const {
    auto it = Demand.find(value);
    return it == Demand.end() ? llvm::APInt() : it->second;
  }

  // 用户按函数钉死的接口：Returns 精确决定 LiveOut（空列表 = void），
  // Params 精确决定入口被观察位并驱动直接调用点的 call_in。
  void initializePinnedSignature(llvm::Function &function,
                                 const NativeSignaturePin &pin) {
    for (const NativeRegisterSlotSpec &spec : pin.Returns) {
      std::optional<NativeSignatureSlot> slot =
          explicitRegisterSlot(spec, Units, Module);
      if (!slot || slot->Unit == nullptr) {
        continue;
      }
      llvm::GlobalVariable *global = slot->Unit->Global;
      auto widthIt = Widths.find(global);
      if (widthIt == Widths.end()) {
        continue;
      }
      addLiveOut(&function, global,
                 rangeMask(widthIt->second, slot->OffsetBits, slot->SizeBits),
                 /*incomingHard=*/true);
    }
    for (const NativeRegisterSlotSpec &spec : pin.Params) {
      std::optional<NativeSignatureSlot> slot =
          explicitRegisterSlot(spec, Units, Module);
      if (!slot || slot->Unit == nullptr) {
        continue;
      }
      llvm::GlobalVariable *global = slot->Unit->Global;
      auto widthIt = Widths.find(global);
      if (widthIt == Widths.end()) {
        continue;
      }
      // 用户钉死的形参必须原样进入 EntryDemanded，不受 MayUseEntry 裁剪。
      addEntryDemanded(&function, global,
                       rangeMask(widthIt->second, slot->OffsetBits,
                                 slot->SizeBits),
                       /*closedReturnEntry=*/true,
                       /*explicitInterfaceUse=*/false,
                       /*incomingHard=*/true);
    }
  }

  // 变参调用点的固定形参集合：已知外部原型取声明 shape；内部函数取结构
  // 效应事实推出的 shape。只用于区分"固定形参"与"变参尾巴"。
  std::set<llvm::GlobalVariable *>
  fixedParamUnitsForCallee(llvm::Function *callee) {
    std::set<llvm::GlobalVariable *> fixed;
    if (callee == nullptr) {
      return fixed;
    }
    SignatureShape shape;
    if (callee->isDeclaration()) {
      // 外部声明的固定形参集合与 Phase 3 同源：已知原型取原型 shape，
      // 未知外部取 Phase 1 交接的 !notdec.external_inputs（可能推成变参）。
      // 只看 Prototypes 会把推断变参调用点的固定参数误算进尾巴序号，
      // 导致逐调用点 vararg hint 过滤错位。
      shape = externalShapeForCall(*callee);
    } else if (Facts.count(callee) != 0) {
      shape = shapeForInternalFunction(*callee, Units, Facts, Abi,
                                       AbiConvention::Internal,
                                       /*allowMidRegisterParams=*/false);
    }
    for (const NativeSignatureSlot &slot : shape.Params) {
      if (slot.Unit != nullptr) {
        fixed.insert(slot.Unit->Global);
      }
    }
    return fixed;
  }

  // 寄存器在变参尾巴里的序号：跳过固定形参已占用的 ABI 输入寄存器后，
  // 该寄存器在整数/浮点输入序列中的 0 基位置。
  std::optional<unsigned>
  varArgTailIndex(llvm::GlobalVariable *global, bool &isFloat,
                  const std::set<llvm::GlobalVariable *> &fixed) const {
    isFloat = false;
    unsigned tailIndex = 0;
    for (const AbiFacts::RegisterSlot &slot : Abi.IntegerInputsInOrder) {
      llvm::GlobalVariable *candidate = nullptr;
      for (auto &[unitGlobal, unit] : Units) {
        if (unit.Name == slot.UnitName) {
          candidate = unitGlobal;
          break;
        }
      }
      if (candidate == nullptr || fixed.count(candidate) != 0) {
        continue;
      }
      if (candidate == global) {
        isFloat = false;
        return tailIndex;
      }
      ++tailIndex;
    }
    tailIndex = 0;
    for (const AbiFacts::RegisterSlot &slot : Abi.FloatInputsInOrder) {
      llvm::GlobalVariable *candidate = nullptr;
      for (auto &[unitGlobal, unit] : Units) {
        if (unit.Name == slot.UnitName) {
          candidate = unitGlobal;
          break;
        }
      }
      if (candidate == nullptr || fixed.count(candidate) != 0) {
        continue;
      }
      if (candidate == global) {
        isFloat = true;
        return tailIndex;
      }
      ++tailIndex;
    }
    return std::nullopt;
  }

  // 外部声明在 Phase 2 的输入形状：与 Phase 3 的 gatherExternalShapes 保持
  // 一致——已知原型优先；否则用 Phase 1 交接的 !notdec.external_inputs。
  SignatureShape externalShapeForCall(llvm::Function &callee) {
    SignatureShape shape;
    if (Prototypes != nullptr &&
        lookupNativeExternalPrototype(*Prototypes, callee.getName()) !=
            nullptr) {
      return shapeForKnownExternal(callee, Units, Abi, *Prototypes);
    }
    auto it = InferredExternalShapes.find(callee.getName());
    if (it == InferredExternalShapes.end()) {
      return shape;
    }
    const NativeExternalCallShape &meta = it->second;
    shape.VarArg = meta.VarArg;
    shape.MaxArgs = meta.MaxArgs;
    for (const NativeRegisterCallInputSlot &input : meta.Inputs) {
      std::optional<NativeSignatureSlot> slot =
          makeSignatureSlotForCallInput(input, Units, Module.getContext());
      if (!slot) {
        return SignatureShape{};
      }
      shape.Params.push_back(*slot);
    }
    return shape;
  }

  bool shapeConsumesGlobal(const SignatureShape &shape,
                           llvm::GlobalVariable *global) const {
    for (const NativeSignatureSlot &slot : shape.Params) {
      if (slot.Unit != nullptr && slot.Unit->Global == global) {
        return true;
      }
    }
    return false;
  }

  // 已知外部声明的固定参数槽可能比 call_in 位段窄（例如 memset 第 2 个
  // 参数是 I8 槽 [0:8)，但 Phase 1 发出的是 [0:64) 的 call_in）。只观察
  // 槽位与 call_in 位段交集对应的位，避免把槽位之外的高位拉进使用闭包和
  // 入口活跃性。
  llvm::APInt
  externalFixedSlotObservedMask(const NativeRegisterBoundaryInfo &boundary,
                                const SignatureShape &shape) const {
    if (boundary.BitWidth == 0) {
      return llvm::APInt(1, 0);
    }
    llvm::APInt observed(boundary.BitWidth, 0);
    const uint64_t callBegin = boundary.BitOffset;
    const uint64_t callEnd = callBegin + boundary.BitWidth;
    for (const NativeSignatureSlot &slot : shape.Params) {
      if (slot.Unit == nullptr || slot.Unit->Global != boundary.Global ||
          slot.SizeBits == 0) {
        continue;
      }
      const uint64_t slotBegin = slot.OffsetBits;
      const uint64_t slotEnd = slotBegin + slot.SizeBits;
      const uint64_t low = std::max(slotBegin, callBegin);
      const uint64_t high = std::min(slotEnd, callEnd);
      if (low >= high) {
        continue;
      }
      observed |= rangeMask(boundary.BitWidth, low - callBegin,
                            static_cast<unsigned>(high - low));
    }
    return observed;
  }

  bool indirectInputsConsumeGlobal(
      const std::vector<NativeRegisterCallInputSlot> &inputs,
      llvm::GlobalVariable *global) const {
    std::string name = unitNameForGlobal(global);
    for (const NativeRegisterCallInputSlot &input : inputs) {
      if (input.Kind == NativeRegisterCallInputSlotKind::Register &&
          input.UnitName == name) {
        return true;
      }
    }
    return false;
  }

  struct IndirectCallReturnHint {
    std::map<llvm::GlobalVariable *, llvm::APInt> Masks;
  };

  // 间接调用点的显式 returns（Options.CallsiteHints 优先，其次 Phase 1
  // 固化的 metadata）。空 returns 列表记录为空 Masks，表示所有寄存器都不是
  // 返回值（void 调用），不能落回 ABI 输出槽。
  void collectIndirectCallReturnHints() {
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr || call->getCalledFunction() != nullptr) {
          continue;
        }
        std::optional<std::vector<NativeRegisterSlotSpec>> specs;
        if (!Options.CallsiteHints.empty()) {
          const NativeCallsiteHint *hint =
              findCallsiteHint(*call, Options.CallsiteHints);
          if (hint != nullptr && hint->Indirect &&
              hint->Returns.has_value()) {
            specs = *hint->Returns;
          }
        }
        if (!specs) {
          specs = readCallsiteIndirectReturnHintMetadata(*call);
        }
        if (!specs) {
          continue;
        }
        IndirectCallReturnHint info;
        bool valid = true;
        for (const NativeRegisterSlotSpec &spec : *specs) {
          std::optional<NativeSignatureSlot> slot =
              explicitRegisterSlot(spec, Units, Module);
          if (!slot || slot->Unit == nullptr) {
            valid = false;
            break;
          }
          llvm::GlobalVariable *global = slot->Unit->Global;
          auto widthIt = Widths.find(global);
          if (widthIt == Widths.end() || widthIt->second == 0) {
            valid = false;
            break;
          }
          llvm::APInt mask =
              rangeMask(widthIt->second, slot->OffsetBits, slot->SizeBits);
          auto it = info.Masks.find(global);
          if (it == info.Masks.end()) {
            info.Masks.emplace(global, mask);
          } else {
            it->second |= mask;
          }
        }
        if (!valid) {
          info.Masks.clear();
        }
        IndirectCallReturnHints[call] = std::move(info);
      }
    }
  }

  std::optional<llvm::APInt>
  indirectCallHintReturnMask(const llvm::CallBase *call,
                             llvm::GlobalVariable *global,
                             unsigned width) const {
    if (call == nullptr || call->getCalledFunction() != nullptr ||
        global == nullptr) {
      return std::nullopt;
    }
    auto it = IndirectCallReturnHints.find(call);
    if (it == IndirectCallReturnHints.end()) {
      return std::nullopt;
    }
    auto maskIt = it->second.Masks.find(global);
    if (maskIt == it->second.Masks.end()) {
      return llvm::APInt(width, 0);
    }
    return normalize(maskIt->second, width);
  }

  void initializeObservations() {
    CurrentPropagationHard = true;
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      auto pinIt = Options.PinnedSignatures.find(function.getName().str());
      if (pinIt != Options.PinnedSignatures.end()) {
        initializePinnedSignature(function, pinIt->second);
      } else if (Callers.count(&function) == 0) {
        initializeAbiReturnLive(function);
      }
      if (Options.Sound) {
        initializeCarrierFirst(function);
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
          if (ret->getReturnValue() != nullptr) {
            enqueueAtUser(*ret, ret->getReturnValue(),
                          fullMaskFor(ret->getReturnValue()));
          }
          continue;
        }
        if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&inst)) {
          if (branch->isConditional()) {
            enqueueAtUser(*branch, branch->getCondition(),
                          fullMaskFor(branch->getCondition()));
          }
          continue;
        }
        if (auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(&inst)) {
          llvm::Value *condition = switchInst->getCondition();
          enqueueAtUser(*switchInst, condition, fullMaskFor(condition));
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
              store->getPointerOperand()->stripPointerCasts());
          if (global != nullptr && Units.count(global) != 0) {
            continue;
          }
          // 未逃逸 notdec_stack.native 帧槽 store 不是初始观察值：只有同帧
          // 被观察 load 或调用点的传出栈实参槽才通过使用闭包传播它的 value。
          if (NonEscapingFrameStores.count(store) != 0) {
            continue;
          }
          // 帧因其他局部缓冲区逃逸时，顶部已证保留的 callee-saved 序言保存
          // 仍不是观察点：它的值不会被任何 load/ptrtoint 使用观察到。
          if (isProvenCalleeSavedFrameStore(*store)) {
            continue;
          }
          if (isSafeLowLocalFrameStore(*store)) {
            continue;
          }
          initializeAddressChain(store->getPointerOperand());
          enqueueAtUser(*store, store->getValueOperand(),
                        fullMaskFor(store->getValueOperand()));
          continue;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
          auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
              load->getPointerOperand()->stripPointerCasts());
          if (global != nullptr && Units.count(global) != 0) {
            // 残留的寄存器读（x87/未解析）：边界读，不再往上传。
            continue;
          }
          initializeAddressChain(load->getPointerOperand());
          continue;
        }
        auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (call == nullptr) {
          continue;
        }
        if (std::optional<NativeRegisterPartialWriteInfo> partial =
                parseNativeRegisterPartialWrite(*call)) {
          enqueue(partial->Value, fullMaskFor(partial->Value));
          continue;
        }
        if (parseNativeRegisterPartialRead(*call)) {
          continue;
        }
        std::optional<NativeRegisterBoundaryInfo> boundary =
            parseNativeRegisterBoundary(*call);
        if (boundary) {
          if (boundary->Kind == NativeRegisterBoundaryKind::CallIn) {
            llvm::CallBase *owner = ownerOf(*call, *boundary);
            llvm::Function *callee =
                owner != nullptr ? owner->getCalledFunction() : nullptr;
            bool calleeHasFacts =
                callee != nullptr && !callee->isDeclaration() &&
                Facts.count(callee) != 0;
            // 逐调用点变参个数：不属于固定形参的 call_in 是 `...` 尾巴。
            // 用户只声明了前 N 个尾巴时，序号 >= N 的多余寄存器不作为初始
            // 观察值，避免把调用点没传的寄存器值拉进使用闭包。
            if (owner != nullptr) {
              std::optional<CallsiteVarArgHintCounts> counts =
                  readCallsiteVarArgHint(*owner);
              if (counts) {
                std::set<llvm::GlobalVariable *> fixed =
                    fixedParamUnitsForCallee(callee);
                bool isFloat = false;
                std::optional<unsigned> tailIndex =
                    varArgTailIndex(boundary->Global, isFloat, fixed);
                if (tailIndex) {
                  const int64_t index = static_cast<int64_t>(*tailIndex);
                  if ((!isFloat && counts->Int >= 0 && index >= counts->Int) ||
                      (isFloat && counts->Float >= 0 &&
                       index >= counts->Float)) {
                    continue;
                  }
                }
              }
            }
            if (calleeHasFacts) {
              // 内部 vararg 调用点：固定形参通道由 EntryDemanded 反向驱动；
              // 但传给 `...` 尾巴的 call_in 不属于 callee 的入口固定形参，
              // 必须作为初始观察值保留，否则 caller 为变参准备的计算链会被
              // 误判为死值。判据用原始结构效应 RawMayUseEntryMask（未发生
              // 位级裁剪）：range 的位不完全被覆盖就是尾巴。
              bool internalVarArgTail = false;
              if (isNativeVarArgFunction(*callee)) {
                unsigned width = 0;
                auto unitIt = Units.find(boundary->Global);
                if (unitIt != Units.end()) {
                  auto widthIt = Widths.find(unitIt->second.Global);
                  if (widthIt != Widths.end()) {
                    width = widthIt->second;
                  }
                }
                llvm::APInt covered;
                auto fnIt = Facts.find(callee);
                if (fnIt != Facts.end()) {
                  auto regIt =
                      fnIt->second.Registers.find(unitNameForGlobal(
                          boundary->Global));
                  if (regIt != fnIt->second.Registers.end()) {
                    const llvm::APInt &raw =
                        regIt->second.RawMayUseEntryMask.getBitWidth() != 0
                            ? regIt->second.RawMayUseEntryMask
                            : regIt->second.MayUseEntryMask;
                    covered = normalize(raw, width);
                  }
                }
                llvm::APInt range =
                    rangeMask(width, boundary->BitOffset, boundary->BitWidth);
                internalVarArgTail =
                    range.isZero() || (covered & range) != range;
              }
              // 固定槽不在这里观察：它的入口被观察位由 EntryDemanded 反向
              // 驱动（见 addEntryDemanded）。
              if (!internalVarArgTail) {
                continue;
              }
              bool isFloat = false;
              if (!varArgTailIndex(boundary->Global, isFloat, {})) {
                continue;
              }
              // Win64 变参浮点实参同步在 GP 槽传递，va_list 只读 GP home area。
              if (isFloat && Win64Abi) {
                continue;
              }
              // 与 Phase 3 appendVarArgTails 对齐：非本地定义值只有调用者
              // 自己就是 vararg 或该寄存器是调用者固定形参时才转下去。此时
              // caller 的 EntryDemanded 还没算出来，先延迟；等该寄存器满足
              // 固定形参覆盖条件时再由 addEntryDemanded 唤醒。
              if (!isNativeLocalDefinitionValue(boundary->Value,
                                               boundary->Global) &&
                  !isNativeVarArgFunction(function)) {
                unsigned width = valueBitWidth(boundary->Value);
                auto widthIt = Widths.find(boundary->Global);
                if (widthIt != Widths.end()) {
                  width = widthIt->second;
                }
                llvm::APInt demanded(width, 0);
                auto fnIt = EntryDemanded.find(&function);
                if (fnIt != EntryDemanded.end()) {
                  auto regIt = fnIt->second.find(boundary->Global);
                  if (regIt != fnIt->second.end()) {
                    demanded = regIt->second;
                  }
                }
                bool covered = false;
                if (Options.Sound) {
                  covered = !demanded.isZero();
                } else {
                  covered =
                      !(demanded & 1).isZero() ||
                      (!demanded.isZero() &&
                       entrySlotAllowsSparseHighBitParam(
                           &function, boundary->Global,
                           factFor(&function, boundary->Global)));
                }
                if (!covered) {
                  DeferredInternalVarArgCallIns[&function][boundary->Global]
                      .push_back(boundary->Value);
                  continue;
                }
              }
              enqueueWithHardness(boundary->Value,
                                  fullMaskFor(boundary->Value),
                                  /*hard=*/false);
            } else if (callee == nullptr) {
              // 间接调用：Phase 1 已经按逐点证据推好了输入槽集合。有该
              // 调用点的 metadata 时只观察其中列出的槽；没有 metadata 的
              // 手写 IR 保持保守行为。
              if (owner != nullptr) {
                auto inputsIt = IndirectCallInputs.find(owner);
                if (inputsIt != IndirectCallInputs.end() &&
                    !indirectInputsConsumeGlobal(inputsIt->second,
                                                 boundary->Global)) {
                  continue;
                }
              }
              enqueueWithHardness(boundary->Value,
                                  fullMaskFor(boundary->Value),
                                  /*hard=*/false);
            } else if (callee->isDeclaration()) {
              SignatureShape shape = externalShapeForCall(*callee);
              if (shape.Params.empty() && !shape.VarArg) {
                // 缺失 metadata（例如裸手写单测）：保留原有保守观察。
                enqueueWithHardness(boundary->Value,
                                    fullMaskFor(boundary->Value),
                                    /*hard=*/false);
                demandCrossRegisterEntryVarArgTail(&function, boundary->Value,
                                                   boundary->Global);
                continue;
              }
              if (shapeConsumesGlobal(shape, boundary->Global)) {
                llvm::APInt observed =
                    externalFixedSlotObservedMask(*boundary, shape);
                if (!observed.isZero()) {
                  const bool knownPrototype =
                      Prototypes != nullptr &&
                      lookupNativeExternalPrototype(
                          *Prototypes, callee->getName()) != nullptr;
                  enqueueWithHardness(boundary->Value, observed,
                                      /*hard=*/knownPrototype);
                }
                continue;
              }
              if (!shape.VarArg) {
                continue;
              }
              // 外部 vararg 尾巴：与 appendVarArgTails 完全一致，只接受
              // 本调用点真正写过的值；未触碰的 entry 不是实参证据。
              // Phase 1 已按逐调用点证据接受并标记的尾巴槽（入口值经
              // callee-saved 转发后本地 SSA 就是同寄存器 entry）必须放行，
              // 不能再被查不到来源证据的 isNativeLocalDefinitionValue 误删。
              const bool phase1AcceptedTail =
                  call->getMetadata("notdec.vararg_forwarded_entry") != nullptr;
              bool isFloat = false;
              if (!varArgTailIndex(boundary->Global, isFloat, {}) ||
                  (!phase1AcceptedTail &&
                   !isNativeLocalDefinitionValue(boundary->Value,
                                                 boundary->Global))) {
                continue;
              }
              // Win64 变参浮点实参同步在 GP 槽传递，跳过 Float 尾巴。
              if (isFloat && Win64Abi) {
                continue;
              }
              enqueueWithHardness(boundary->Value,
                                  fullMaskFor(boundary->Value),
                                  /*hard=*/false);
              demandCrossRegisterEntryVarArgTail(&function, boundary->Value,
                                                 boundary->Global);
            } else {
              // 内部 callee 但缺结构效应事实：保持原有保守观察。
              enqueueWithHardness(boundary->Value,
                                  fullMaskFor(boundary->Value),
                                  /*hard=*/false);
            }
          }
          continue;
        }
        if (!isAnalyzableCall(*call)) {
          // 有副作用的 void LLVM mem intrinsic（memcpy/memset/memmove 家族）：
          // 执行本身可观察，dst/src/len（memset 的 value/len）必须作为初始
          // 观察值入队，指针参数再经地址链拉入整数派生。其余非可分析调用
          // （辅助标记、结果无人观察的纯值 intrinsic）不在此处入队：纯值
          // intrinsic 的操作数由 processValue 在结果被观察时反向传播。
          llvm::Function *callee = call->getCalledFunction();
          bool isMemIntrinsic =
              callee != nullptr && callee->isIntrinsic() &&
              (callee->getName().starts_with("llvm.memcpy") ||
               callee->getName().starts_with("llvm.memset") ||
               callee->getName().starts_with("llvm.memmove"));
          // notdec.sysreg.write.* 写入线程级浮点控制/状态寄存器，也是可观察
          // 副作用：其值实参必须进入初始观察值，否则把入口寄存器写入
          // fpcr/fpsr/MXCSR 的函数会丢掉入口形参。
          bool isSysRegWrite =
              callee != nullptr &&
              isNativeSysRegWriteIntrinsicName(callee->getName());
          if (isMemIntrinsic || isSysRegWrite) {
            for (llvm::Value *arg : call->args()) {
              if (llvm::isa<llvm::MetadataAsValue>(arg)) {
                continue;
              }
              enqueueAtUser(*call, arg, fullMaskFor(arg));
              if (arg->getType()->isPointerTy()) {
                initializeAddressChain(arg);
              }
            }
          }
          continue;
        }
        initializeOutgoingStackArguments(*call);
        for (llvm::Value *arg : call->args()) {
          enqueueAtUser(*call, arg, fullMaskFor(arg));
        }
        // 间接调用的目标操作数同样是调用点必须观察的值：目标来自入口寄存器
        // 时，它必须进入该寄存器的入口活跃性并成为函数指针形参。
        if (call->getCalledFunction() == nullptr ||
            !llvm::isa<llvm::Function>(
                call->getCalledOperand()->stripPointerCasts())) {
          initializeAddressChain(call->getCalledOperand());
        }
      }
    }
  }

  void initializeAddressChain(llvm::Value *value) {
    llvm::SmallVector<llvm::Value *, 8> worklist{value};
    llvm::SmallPtrSet<llvm::Value *, 8> seen;
    unsigned budget = 32;
    while (!worklist.empty() && budget-- != 0) {
      llvm::Value *current = worklist.pop_back_val();
      if (current == nullptr || !seen.insert(current).second) {
        continue;
      }
      llvm::Value *stripped = current->stripPointerCasts();
      if (stripped->getType()->isIntegerTy()) {
        enqueue(stripped, fullMaskFor(stripped));
        continue;
      }
      if (!stripped->getType()->isPointerTy()) {
        continue;
      }
      auto *user = llvm::dyn_cast<llvm::User>(stripped);
      if (user == nullptr) {
        continue;
      }
      for (llvm::Value *operand : user->operand_values()) {
        worklist.push_back(operand);
      }
    }
  }

  void initializeAbiReturnLive(llvm::Function &function) {
    if (Abi.IntegerOutputsInOrder.empty()) {
      return;
    }
    const AbiFacts::RegisterSlot &slot = Abi.IntegerOutputsInOrder.front();
    llvm::GlobalVariable *global = nullptr;
    for (auto &[candidate, unit] : Units) {
      if (unit.Name == slot.UnitName) {
        global = candidate;
        break;
      }
    }
    if (global == nullptr) {
      return;
    }
    unsigned width = Widths[global];
    bool narrowHighBits = false;
    if (!Options.Sound && Abi.Inputs.count(slot.UnitName) == 0 &&
        !isNativeVarArgFunction(function)) {
      // 无调用者的根函数不一定是返回值函数：析构 / `_M_erase` 这类 void
      // 函数可能在一条正常 ret 路径上从未写过返回寄存器。结构效应事实里
      // “入口值低字节可以原样到达出口、且从未被读”说明该路径存在，此时不
      // 能注入 ABI 返回槽的出口活跃性。
      if (const SummaryRegisterFact *fact = factFor(&function, global)) {
        if (normalize(fact->MayBeDefinedMask, width).isZero()) {
          return;
        }
        llvm::APInt rawUse = normalize(
            fact->RawMayUseEntryMask.getBitWidth() != 0
                ? fact->RawMayUseEntryMask
                : fact->MayUseEntryMask,
            width);
        llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
        llvm::APInt lowByte =
            llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
        if (width >= 8 && (rawUse & lowByte).isZero()) {
          if ((mayEntry & lowByte) == lowByte) {
            return;
          }
        }
        // 判据 A：低 8 位已定值（入口低字节不可能是出口值），但入口
        // [8:32) 的未初始化垃圾可能原样到达出口。典型是 `setcc al; ...;
        // ret` 这类 bool 返回，只应注入低 8 位的返回活跃性。放宽到低字节
        // rawUse 判空后，还必须保守验证低字节出口不依赖 primary 入口，
        // 避免 add/shift 把入口高位带入低字节时误收窄（Add 负例护栏）。
        if (width >= 32 && (rawUse & lowByte).isZero()) {
          llvm::APInt upperTo32 = rangeMask(width, 8, 24);
          if ((mayEntry & lowByte).isZero() &&
              !(mayEntry & upperTo32).isZero() &&
              !exitLowByteMayReachWitnessEntry(function, global, &function,
                                               global)) {
            narrowHighBits = true;
          }
        }
      }
      // 出口值全部来自已知 void 外部调用的 clobber 或未写入的入口值：
      // 该根函数没有真正的返回值，不能注入 ABI 返回槽的出口活跃性。
      std::set<const llvm::Function *> visitedFunctions;
      if (exitRegisterHasOnlyVoidOrEntrySources(function, global,
                                                visitedFunctions)) {
        return;
      }
      // 只要任意一条正常出口路径的低 8 位明确只来自已知 void/noreturn
      // 调用的 clobber，就说明该根函数没有真正的返回值。
      std::set<const llvm::Function *> anyVoidVisitedFunctions;
      if (exitRegisterHasAnyKnownVoidClobberPath(
              function, global, anyVoidVisitedFunctions)) {
        return;
      }
      // 判据 B：出口 [8:32) 暴露的是已证保留 callee-saved 寄存器的入口
      // 高位垃圾（典型 `setcc bl; mov eax, ebx; ret`），低 8 位本身不是
      // 来自该入口。不能把高位垃圾当成返回值观察。
      if (!narrowHighBits && width >= 32) {
        std::set<const llvm::Function *> upperVisitedFunctions;
        if (exitUpperBitsReachPreservedCalleeSavedEntry(
                function, global, upperVisitedFunctions)) {
          narrowHighBits = true;
        } else if (const SummaryRegisterFact *fact =
                       factFor(&function, global)) {
          // 判据 B 扩展：高位来自调用后非主整型输出寄存器（如 RDX）的
          // call_out clobber，而低 8 位已本地定值、入口低字节不可能到达
          // 出口。典型 `call; setg dl; mov eax, edx; ret` 的 bool 返回。
          llvm::APInt lowByte =
              llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
          llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
          std::set<const llvm::Function *> nonPrimaryVisitedFunctions;
          if ((mayEntry & lowByte).isZero() &&
              exitUpperBitsReachNonPrimaryIntegerCallClobber(
                  function, global, nonPrimaryVisitedFunctions)) {
            narrowHighBits = true;
          }
        }
      }
      // 判据 C：低 8 位出口完全本地定值、与自身入口位级无关，而出口
      // [8:32) 确实被某个具有未初始化高位入口的寄存器（含根函数自身
      // primary 作为 witnessReg 的特例）污染。典型 `setcc al; setcc dl;
      // and/or eax, edx; ret`：32 位合并把入口未初始化高位带进出口，但
      // 返回值只有低 8 位。判据 A、B 都不覆盖这种情况。
      if (!narrowHighBits && width >= 32) {
        if (const SummaryRegisterFact *fact = factFor(&function, global)) {
          llvm::APInt rawUse = normalize(
              fact->RawMayUseEntryMask.getBitWidth() != 0
                  ? fact->RawMayUseEntryMask
                  : fact->MayUseEntryMask,
              width);
          llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
          llvm::APInt lowByte =
              llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
          if ((mayEntry & lowByte).isZero() &&
              (rawUse & lowByte).isZero() &&
              exitUpperBitsReachUninitializedEntryWithoutLowByte(function,
                                                                global)) {
            narrowHighBits = true;
          }
        }
      }
      // 判据 D（void callee clobber）：根函数自身入口低字节不可能到达出口，
      // 而出口 [8:32) 到达已证 void 返回 callee 的 call_out(@primary)
      // clobber。典型根函数调用 void helper 后直接写低字节 bool 并返回，
      // 高位只是 void callee 改写过的垃圾，不能当成返回值观察。
      if (!narrowHighBits && width >= 32) {
        if (const SummaryRegisterFact *fact = factFor(&function, global)) {
          llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
          llvm::APInt lowByte =
              llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
          if ((mayEntry & lowByte).isZero() &&
              exitUpperBitsReachVoidCalleeClobberWithoutLowByte(function,
                                                                global)) {
            narrowHighBits = true;
          }
        }
      }
    }
    llvm::APInt mask(width, 0);
    if (slot.SizeBits != 0) {
      mask = rangeMask(width, slot.OffsetBits, slot.SizeBits);
    }
    if (mask.isZero()) {
      mask = llvm::APInt::getAllOnes(width);
    }
    if (narrowHighBits) {
      mask = llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
    }
    addLiveOut(&function, global, mask, /*incomingHard=*/true);
  }

  void initializeCarrierFirst(llvm::Function &function) {
    auto factsIt = Facts.find(&function);
    if (factsIt == Facts.end()) {
      return;
    }
    for (auto &[global, unit] : Units) {
      if (Ignored.count(unit.Name) != 0 || isSegmentBaseUnit(unit.Name) ||
          Widths[global] > 64) {
        // sound 模式不为 ZMM 这类宽向量初始化 carrier（否则 hexx64 会爆）。
        continue;
      }
      auto regIt = factsIt->second.Registers.find(unit.Name);
      if (regIt == factsIt->second.Registers.end()) {
        continue;
      }
      llvm::APInt defined =
          normalize(regIt->second.MayBeDefinedMask, Widths[global]);
      if (!defined.isZero()) {
        addLiveOut(&function, global, defined, /*incomingHard=*/true);
      }
    }
  }

  const SummaryRegisterFact *factFor(llvm::Function *function,
                                     llvm::GlobalVariable *global) const {
    auto fnIt = Facts.find(function);
    if (fnIt == Facts.end()) {
      return nullptr;
    }
    for (auto &[candidate, unit] : Units) {
      if (candidate == global) {
        auto regIt = fnIt->second.Registers.find(unit.Name);
        return regIt == fnIt->second.Registers.end() ? nullptr : &regIt->second;
      }
    }
    return nullptr;
  }

  // 已证保留的 callee-saved 入口：ABI 标记 Unaffected，且本函数的原始结构
  // 效应事实表明从未定义过该寄存器（只保存/恢复，没当参数或临时寄存器用）。
  bool isPreservedCalleeSavedEntry(
      const NativeRegisterBoundaryInfo &boundary, llvm::Function &owner,
      bool requireUpperBits) {
    if (boundary.Kind != NativeRegisterBoundaryKind::Entry ||
        boundary.Global == nullptr || boundary.BitWidth == 0) {
      return false;
    }
    if (requireUpperBits &&
        (boundary.BitOffset >= 32 ||
         boundary.BitOffset + boundary.BitWidth <= 8)) {
      return false;
    }
    auto unitIt = Units.find(boundary.Global);
    if (unitIt == Units.end() ||
        Abi.Unaffected.count(unitIt->second.Name) == 0) {
      return false;
    }
    auto widthIt = Widths.find(boundary.Global);
    if (widthIt == Widths.end()) {
      return false;
    }
    const SummaryRegisterFact *fact = factFor(&owner, boundary.Global);
    if (fact == nullptr) {
      return false;
    }
    return normalize(fact->MayBeDefinedMask, widthIt->second).isZero();
  }

  // 低 8 位是否可以证明恒为零（用于判断 Or/And 的另一个操作数是否可能
  // 影响低字节）。只在能证明时返回 true，保守情形返回 false。
  // visited 沿当前递归路径共享：插入失败即回边（循环 PHI / 自引用 select /
  // or），按不可证明返回 false；返回前必须 erase，让兄弟分支各自独立判断，
  // 避免同一个值在两条分支上出现时被误当成回边。depth 再给一条硬上限，
  // 防止病态表达式图把栈打爆。
  bool valueLowByteDefinitelyZero(llvm::Value *value,
                                  std::set<const llvm::Value *> &visited,
                                  unsigned depth = 0) {
    if (value == nullptr || depth > 32) {
      return false;
    }
    if (!visited.insert(value).second) {
      // 环路回边：没有能证明成立的基础情形，保守返回 false。
      return false;
    }
    struct EraseOnReturn {
      std::set<const llvm::Value *> &Visited;
      const llvm::Value *Key;
      ~EraseOnReturn() { Visited.erase(Key); }
    } eraseOnReturn{visited, value};
    if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
      const llvm::APInt &bits = constant->getValue();
      if (bits.getBitWidth() <= 8) {
        return bits.isZero();
      }
      return (bits & llvm::APInt::getLowBitsSet(bits.getBitWidth(), 8))
          .isZero();
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      if (phi->getNumIncomingValues() == 0) {
        return false;
      }
      for (llvm::Value *incoming : phi->incoming_values()) {
        if (!valueLowByteDefinitelyZero(incoming, visited, depth + 1)) {
          return false;
        }
      }
      return true;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return valueLowByteDefinitelyZero(select->getTrueValue(), visited,
                                        depth + 1) &&
             valueLowByteDefinitelyZero(select->getFalseValue(), visited,
                                        depth + 1);
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::Or: {
        return valueLowByteDefinitelyZero(binary->getOperand(0), visited,
                                          depth + 1) &&
               valueLowByteDefinitelyZero(binary->getOperand(1), visited,
                                          depth + 1);
      }
      case llvm::Instruction::And: {
        auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        llvm::Value *other = binary->getOperand(0);
        if (constant == nullptr) {
          constant = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
          other = binary->getOperand(1);
        }
        if (constant == nullptr) {
          return false;
        }
        unsigned width = valueBitWidth(value);
        llvm::APInt mask = normalize(constant->getValue(), width);
        (void)other;
        return (mask & llvm::APInt::getLowBitsSet(width, std::min(width, 8u))).isZero();
      }
      case llvm::Instruction::Shl: {
        auto *shift = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        return shift != nullptr && shift->getLimitedValue() >= 8;
      }
      default:
        return false;
      }
    }
    return false;
  }

  bool exitFunctionUpperBitsReachPreservedCalleeSavedEntry(
      llvm::Function &function, llvm::GlobalVariable *global, unsigned depth,
      std::set<const llvm::Function *> &visitedFunctions) {
    if (depth > 6 || !visitedFunctions.insert(&function).second) {
      return false;
    }
    auto exitsIt = ExitNodes.find(&function);
    if (exitsIt == ExitNodes.end()) {
      return false;
    }
    for (llvm::CallInst *node : exitsIt->second) {
      std::optional<NativeRegisterBoundaryInfo> boundary =
          parseNativeRegisterBoundary(*node);
      if (!boundary || boundary->Global != global ||
          boundary->BitWidth == 0) {
        continue;
      }
      if (boundary->BitOffset >= 32 ||
          boundary->BitOffset + boundary->BitWidth <= 8) {
        continue;
      }
      std::set<const llvm::Value *> visitedValues;
      if (exitValueReachesPreservedCalleeSavedEntry(
              boundary->Value, function, global, depth, visitedValues,
              visitedFunctions)) {
        return true;
      }
    }
    return false;
  }

  // 出口 [8:32) 的来源是否沿 phi/select/cast/lshr/shl/and/or 直接到达
  // 已证保留的 callee-saved 入口值。内部 callee 的 call_out 允许有界递归。
  bool exitValueReachesPreservedCalleeSavedEntry(
      llvm::Value *value, llvm::Function &owner,
      llvm::GlobalVariable *global, unsigned depth,
      std::set<const llvm::Value *> &visitedValues,
      std::set<const llvm::Function *> &visitedFunctions) {
    if (value == nullptr || !visitedValues.insert(value).second) {
      return false;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      return exitValueReachesPreservedCalleeSavedEntry(
          cast->getOperand(0), owner, global, depth, visitedValues,
          visitedFunctions);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        if (exitValueReachesPreservedCalleeSavedEntry(
                incoming, owner, global, depth, visitedValues,
                visitedFunctions)) {
          return true;
        }
      }
      return false;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return exitValueReachesPreservedCalleeSavedEntry(
                 select->getTrueValue(), owner, global, depth, visitedValues,
                 visitedFunctions) ||
             exitValueReachesPreservedCalleeSavedEntry(
                 select->getFalseValue(), owner, global, depth, visitedValues,
                 visitedFunctions);
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::And:
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
          unsigned width = valueBitWidth(value);
          llvm::APInt mask = normalize(constant->getValue(), width);
          if (!(mask & rangeMask(width, 8, 24)).isZero()) {
            return exitValueReachesPreservedCalleeSavedEntry(
                binary->getOperand(0), owner, global, depth, visitedValues,
                visitedFunctions);
          }
          return false;
        }
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
          unsigned width = valueBitWidth(value);
          llvm::APInt mask = normalize(constant->getValue(), width);
          if (!(mask & rangeMask(width, 8, 24)).isZero()) {
            return exitValueReachesPreservedCalleeSavedEntry(
                binary->getOperand(1), owner, global, depth, visitedValues,
                visitedFunctions);
          }
          return false;
        }
        return exitValueReachesPreservedCalleeSavedEntry(
                   binary->getOperand(0), owner, global, depth, visitedValues,
                   visitedFunctions) ||
               exitValueReachesPreservedCalleeSavedEntry(
                   binary->getOperand(1), owner, global, depth, visitedValues,
                   visitedFunctions);
      case llvm::Instruction::Or:
        return exitValueReachesPreservedCalleeSavedEntry(
                   binary->getOperand(0), owner, global, depth, visitedValues,
                   visitedFunctions) ||
               exitValueReachesPreservedCalleeSavedEntry(
                   binary->getOperand(1), owner, global, depth, visitedValues,
                   visitedFunctions);
      case llvm::Instruction::LShr:
        return exitValueReachesPreservedCalleeSavedEntry(
            binary->getOperand(0), owner, global, depth, visitedValues,
            visitedFunctions);
      case llvm::Instruction::Shl: {
        auto *shift = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (shift != nullptr && shift->getLimitedValue() >= 32) {
          return false;
        }
        return exitValueReachesPreservedCalleeSavedEntry(
            binary->getOperand(0), owner, global, depth, visitedValues,
            visitedFunctions);
      }
      default:
        return false;
      }
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(value);
    if (call == nullptr) {
      return false;
    }
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*call);
    if (!boundary) {
      return false;
    }
    if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
      return isPreservedCalleeSavedEntry(*boundary, owner,
                                         /*requireUpperBits=*/true);
    }
    if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
        boundary->Global != global) {
      return false;
    }
    llvm::CallBase *callOwner = ownerOf(*call, *boundary);
    if (callOwner == nullptr) {
      return false;
    }
    llvm::Function *callee = callOwner->getCalledFunction();
    if (callee == nullptr || callee->isDeclaration() || depth >= 6) {
      return false;
    }
    if (exitFunctionUpperBitsReachPreservedCalleeSavedEntry(
            *callee, global, depth + 1, visitedFunctions)) {
      return true;
    }
    auto widthIt = Widths.find(boundary->Global);
    if (widthIt == Widths.end()) {
      return false;
    }
    const SummaryRegisterFact *calleeFact =
        factFor(callee, boundary->Global);
    if (calleeFact == nullptr) {
      return false;
    }
    llvm::APInt calleeUpper = normalize(calleeFact->MayBeDefinedMask,
                                        widthIt->second) &
                              rangeMask(widthIt->second, 8, 24);
    if (!calleeUpper.isZero()) {
      return false;
    }
    // callee 不改写 [8:32)：call_out 透传调用前的值。
    return exitValueReachesPreservedCalleeSavedEntry(
        boundary->Value, owner, global, depth + 1, visitedValues,
        visitedFunctions);
  }

  bool exitFunctionLowByteReachesPreservedCalleeSavedEntry(
      llvm::Function &function, llvm::GlobalVariable *global, unsigned depth,
      std::set<const llvm::Function *> &visitedFunctions) {
    if (depth > 6 || !visitedFunctions.insert(&function).second) {
      return false;
    }
    auto exitsIt = ExitNodes.find(&function);
    if (exitsIt == ExitNodes.end()) {
      return false;
    }
    for (llvm::CallInst *node : exitsIt->second) {
      std::optional<NativeRegisterBoundaryInfo> boundary =
          parseNativeRegisterBoundary(*node);
      if (!boundary || boundary->Global != global ||
          boundary->BitWidth == 0 || boundary->BitOffset >= 8) {
        continue;
      }
      std::set<const llvm::Value *> visitedValues;
      if (exitValueLowByteReachesPreservedCalleeSavedEntry(
              boundary->Value, function, global, depth, visitedValues,
              visitedFunctions)) {
        return true;
      }
    }
    return false;
  }

  // 低 8 位是否可能来自已证保留的 callee-saved 入口。判据 B 的安全边界：
  // 低字节本身来自该入口时不能把高位收窄（否则会把低位的入口参数需求
  // 一起丢掉）。
  bool exitValueLowByteReachesPreservedCalleeSavedEntry(
      llvm::Value *value, llvm::Function &owner,
      llvm::GlobalVariable *global, unsigned depth,
      std::set<const llvm::Value *> &visitedValues,
      std::set<const llvm::Function *> &visitedFunctions) {
    if (value == nullptr || !visitedValues.insert(value).second) {
      return false;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      return exitValueLowByteReachesPreservedCalleeSavedEntry(
          cast->getOperand(0), owner, global, depth, visitedValues,
          visitedFunctions);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        if (exitValueLowByteReachesPreservedCalleeSavedEntry(
                incoming, owner, global, depth, visitedValues,
                visitedFunctions)) {
          return true;
        }
      }
      return false;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return exitValueLowByteReachesPreservedCalleeSavedEntry(
                 select->getTrueValue(), owner, global, depth, visitedValues,
                 visitedFunctions) ||
             exitValueLowByteReachesPreservedCalleeSavedEntry(
                 select->getFalseValue(), owner, global, depth, visitedValues,
                 visitedFunctions);
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::Or: {
        std::set<const llvm::Value *> leftVisited;
        std::set<const llvm::Value *> rightVisited;
        bool leftZero =
            valueLowByteDefinitelyZero(binary->getOperand(0), leftVisited);
        bool rightZero =
            valueLowByteDefinitelyZero(binary->getOperand(1), rightVisited);
        if (leftZero && rightZero) {
          return false;
        }
        if (leftZero) {
          return exitValueLowByteReachesPreservedCalleeSavedEntry(
              binary->getOperand(1), owner, global, depth, visitedValues,
              visitedFunctions);
        }
        if (rightZero) {
          return exitValueLowByteReachesPreservedCalleeSavedEntry(
              binary->getOperand(0), owner, global, depth, visitedValues,
              visitedFunctions);
        }
        return exitValueLowByteReachesPreservedCalleeSavedEntry(
                   binary->getOperand(0), owner, global, depth, visitedValues,
                   visitedFunctions) ||
               exitValueLowByteReachesPreservedCalleeSavedEntry(
                   binary->getOperand(1), owner, global, depth, visitedValues,
                   visitedFunctions);
      }
      case llvm::Instruction::And:
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
          unsigned width = valueBitWidth(value);
          llvm::APInt mask = normalize(constant->getValue(), width);
          if ((mask & llvm::APInt::getLowBitsSet(width, std::min(width, 8u))).isZero()) {
            return false;
          }
          return exitValueLowByteReachesPreservedCalleeSavedEntry(
              binary->getOperand(0), owner, global, depth, visitedValues,
              visitedFunctions);
        }
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
          unsigned width = valueBitWidth(value);
          llvm::APInt mask = normalize(constant->getValue(), width);
          if ((mask & llvm::APInt::getLowBitsSet(width, std::min(width, 8u))).isZero()) {
            return false;
          }
          return exitValueLowByteReachesPreservedCalleeSavedEntry(
              binary->getOperand(1), owner, global, depth, visitedValues,
              visitedFunctions);
        }
        return exitValueLowByteReachesPreservedCalleeSavedEntry(
                   binary->getOperand(0), owner, global, depth, visitedValues,
                   visitedFunctions) ||
               exitValueLowByteReachesPreservedCalleeSavedEntry(
                   binary->getOperand(1), owner, global, depth, visitedValues,
                   visitedFunctions);
      case llvm::Instruction::LShr:
        return exitValueLowByteReachesPreservedCalleeSavedEntry(
            binary->getOperand(0), owner, global, depth, visitedValues,
            visitedFunctions);
      case llvm::Instruction::Shl: {
        auto *shift = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (shift != nullptr && shift->getLimitedValue() >= 8) {
          return false;
        }
        return exitValueLowByteReachesPreservedCalleeSavedEntry(
            binary->getOperand(0), owner, global, depth, visitedValues,
            visitedFunctions);
      }
      default:
        return false;
      }
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(value);
    if (call == nullptr) {
      return false;
    }
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*call);
    if (!boundary) {
      return false;
    }
    if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
      return isPreservedCalleeSavedEntry(*boundary, owner,
                                         /*requireUpperBits=*/false);
    }
    if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
        boundary->Global != global) {
      return false;
    }
    llvm::CallBase *callOwner = ownerOf(*call, *boundary);
    if (callOwner == nullptr) {
      return false;
    }
    llvm::Function *callee = callOwner->getCalledFunction();
    if (callee == nullptr || callee->isDeclaration() || depth >= 6) {
      return false;
    }
    if (exitFunctionLowByteReachesPreservedCalleeSavedEntry(
            *callee, global, depth + 1, visitedFunctions)) {
      return true;
    }
    auto widthIt = Widths.find(boundary->Global);
    if (widthIt == Widths.end()) {
      return false;
    }
    const SummaryRegisterFact *calleeFact =
        factFor(callee, boundary->Global);
    if (calleeFact == nullptr) {
      return false;
    }
    llvm::APInt calleeLow =
        normalize(calleeFact->MayBeDefinedMask, widthIt->second) &
        llvm::APInt::getLowBitsSet(widthIt->second, std::min(widthIt->second, 8u));
    if (!calleeLow.isZero()) {
      return false;
    }
    return exitValueLowByteReachesPreservedCalleeSavedEntry(
        boundary->Value, owner, global, depth + 1, visitedValues,
        visitedFunctions);
  }

  // 判据 B：出口 [8:32) 的任意路径到达已证保留 callee-saved 入口，而低 8
  // 位不是来自这类入口。只扫描真正覆盖 [8:32) 的 exit 节点。
  bool exitUpperBitsReachPreservedCalleeSavedEntry(
      llvm::Function &function, llvm::GlobalVariable *global,
      std::set<const llvm::Function *> &visitedFunctions) {
    auto exitsIt = ExitNodes.find(&function);
    if (exitsIt == ExitNodes.end()) {
      return false;
    }
    bool foundUpperEntry = false;
    for (llvm::CallInst *node : exitsIt->second) {
      std::optional<NativeRegisterBoundaryInfo> boundary =
          parseNativeRegisterBoundary(*node);
      if (!boundary || boundary->Global != global ||
          boundary->BitWidth == 0) {
        continue;
      }
      if (boundary->BitOffset >= 32 ||
          boundary->BitOffset + boundary->BitWidth <= 8) {
        continue;
      }
      std::set<const llvm::Value *> visitedValues;
      if (exitValueReachesPreservedCalleeSavedEntry(
              boundary->Value, function, global, /*depth=*/0, visitedValues,
              visitedFunctions)) {
        foundUpperEntry = true;
        break;
      }
    }
    if (!foundUpperEntry) {
      return false;
    }
    std::set<const llvm::Function *> lowVisitedFunctions;
    for (llvm::CallInst *node : exitsIt->second) {
      std::optional<NativeRegisterBoundaryInfo> boundary =
          parseNativeRegisterBoundary(*node);
      if (!boundary || boundary->Global != global ||
          boundary->BitWidth == 0 || boundary->BitOffset >= 8) {
        continue;
      }
      std::set<const llvm::Value *> visitedValues;
      if (exitValueLowByteReachesPreservedCalleeSavedEntry(
              boundary->Value, function, global, /*depth=*/0, visitedValues,
              lowVisitedFunctions)) {
        return false;
      }
    }
    return true;
  }

  bool isNonPrimaryIntegerOutput(llvm::GlobalVariable *global,
                                llvm::GlobalVariable *primary) const {
    if (global == nullptr || global == primary) {
      return false;
    }
    std::string name = unitNameForGlobal(global);
    if (name.empty()) {
      return false;
    }
    for (const AbiFacts::RegisterSlot &slot : Abi.IntegerOutputsInOrder) {
      if (slot.UnitName == name) {
        return true;
      }
    }
    return false;
  }

  // 调用后的非主整型输出寄存器是否可能改写 [8:32)。内部 callee 看结构效应
  // MayBeDefined；未知 / 间接 / 外部调用按 ABI 非 preserved 寄存器保守认定。
  bool callMayClobberRegisterUpper(llvm::CallBase &call,
                                   llvm::GlobalVariable *global) {
    auto widthIt = Widths.find(global);
    if (widthIt == Widths.end()) {
      return false;
    }
    unsigned width = widthIt->second;
    llvm::Function *callee = call.getCalledFunction();
    if (callee != nullptr && !callee->isDeclaration() &&
        Facts.count(callee) != 0) {
      const SummaryRegisterFact *fact = factFor(callee, global);
      if (fact == nullptr) {
        return false;
      }
      return !(normalize(fact->MayBeDefinedMask, width) &
               rangeMask(width, 8, 24))
                  .isZero();
    }
    std::string name = unitNameForGlobal(global);
    return !name.empty() && Abi.Unaffected.count(name) == 0;
  }

  // 出口 [8:32) 是否沿 phi/select/cast/and/or/shl/lshr 到达某次调用的
  // 非主整型输出寄存器 call_out（如 RDX），且该调用可能改写它的高位。
  bool exitValueReachesNonPrimaryIntegerCallOut(
      llvm::Value *value, llvm::Function &owner,
      llvm::GlobalVariable *primary, unsigned depth,
      std::set<const llvm::Value *> &visitedValues) {
    if (value == nullptr || depth > 6 ||
        !visitedValues.insert(value).second) {
      return false;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      return exitValueReachesNonPrimaryIntegerCallOut(
          cast->getOperand(0), owner, primary, depth, visitedValues);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        if (exitValueReachesNonPrimaryIntegerCallOut(
                incoming, owner, primary, depth, visitedValues)) {
          return true;
        }
      }
      return false;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return exitValueReachesNonPrimaryIntegerCallOut(
                 select->getTrueValue(), owner, primary, depth,
                 visitedValues) ||
             exitValueReachesNonPrimaryIntegerCallOut(
                 select->getFalseValue(), owner, primary, depth,
                 visitedValues);
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::And:
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
          unsigned width = valueBitWidth(value);
          llvm::APInt mask = normalize(constant->getValue(), width);
          if ((mask & rangeMask(width, 8, 24)).isZero()) {
            return false;
          }
          return exitValueReachesNonPrimaryIntegerCallOut(
              binary->getOperand(0), owner, primary, depth, visitedValues);
        }
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
          unsigned width = valueBitWidth(value);
          llvm::APInt mask = normalize(constant->getValue(), width);
          if ((mask & rangeMask(width, 8, 24)).isZero()) {
            return false;
          }
          return exitValueReachesNonPrimaryIntegerCallOut(
              binary->getOperand(1), owner, primary, depth, visitedValues);
        }
        return exitValueReachesNonPrimaryIntegerCallOut(
                   binary->getOperand(0), owner, primary, depth,
                   visitedValues) ||
               exitValueReachesNonPrimaryIntegerCallOut(
                   binary->getOperand(1), owner, primary, depth,
                   visitedValues);
      case llvm::Instruction::Or:
        return exitValueReachesNonPrimaryIntegerCallOut(
                   binary->getOperand(0), owner, primary, depth,
                   visitedValues) ||
               exitValueReachesNonPrimaryIntegerCallOut(
                   binary->getOperand(1), owner, primary, depth,
                   visitedValues);
      case llvm::Instruction::LShr:
        return exitValueReachesNonPrimaryIntegerCallOut(
            binary->getOperand(0), owner, primary, depth, visitedValues);
      case llvm::Instruction::Shl: {
        auto *shift = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (shift != nullptr && shift->getLimitedValue() >= 32) {
          return false;
        }
        return exitValueReachesNonPrimaryIntegerCallOut(
            binary->getOperand(0), owner, primary, depth, visitedValues);
      }
      default:
        return false;
      }
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(value);
    if (call == nullptr) {
      return false;
    }
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*call);
    if (!boundary || boundary->Kind == NativeRegisterBoundaryKind::Entry) {
      return false;
    }
    if (boundary->Kind != NativeRegisterBoundaryKind::CallOut) {
      return false;
    }
    llvm::CallBase *callOwner = ownerOf(*call, *boundary);
    if (callOwner == nullptr || callOwner->getFunction() != &owner) {
      return false;
    }
    if (boundary->Global != primary) {
      return isNonPrimaryIntegerOutput(boundary->Global, primary) &&
             callMayClobberRegisterUpper(*callOwner, boundary->Global);
    }
    // 主返回寄存器的 call_out 只是透传时继续追调用前的值；它不是本次要
    // 找的非主输出寄存器 clobber。
    llvm::Function *callee = callOwner->getCalledFunction();
    if (callee == nullptr || callee->isDeclaration() || depth >= 6) {
      return false;
    }
    auto widthIt = Widths.find(boundary->Global);
    if (widthIt == Widths.end()) {
      return false;
    }
    const SummaryRegisterFact *calleeFact =
        factFor(callee, boundary->Global);
    if (calleeFact == nullptr ||
        !(normalize(calleeFact->MayBeDefinedMask, widthIt->second) &
          rangeMask(widthIt->second, 8, 24))
             .isZero()) {
      return false;
    }
    return exitValueReachesNonPrimaryIntegerCallOut(
        boundary->Value, owner, primary, depth + 1, visitedValues);
  }

  // 判据 B 扩展的安全边界：出口低 8 位不能依赖任何非主寄存器的 Entry /
  // CallOut。低字节已经本地定值的 bool 返回才允许收窄高位。
  bool exitValueLowByteReachesNonPrimaryBoundary(
      llvm::Value *value, llvm::Function &owner,
      llvm::GlobalVariable *primary, unsigned depth,
      std::set<const llvm::Value *> &visitedValues) {
    if (value == nullptr || depth > 6 ||
        !visitedValues.insert(value).second) {
      return false;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      return exitValueLowByteReachesNonPrimaryBoundary(
          cast->getOperand(0), owner, primary, depth, visitedValues);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        if (exitValueLowByteReachesNonPrimaryBoundary(
                incoming, owner, primary, depth, visitedValues)) {
          return true;
        }
      }
      return false;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return exitValueLowByteReachesNonPrimaryBoundary(
                 select->getTrueValue(), owner, primary, depth,
                 visitedValues) ||
             exitValueLowByteReachesNonPrimaryBoundary(
                 select->getFalseValue(), owner, primary, depth,
                 visitedValues);
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::Or: {
        std::set<const llvm::Value *> leftVisited;
        std::set<const llvm::Value *> rightVisited;
        bool leftZero =
            valueLowByteDefinitelyZero(binary->getOperand(0), leftVisited);
        bool rightZero =
            valueLowByteDefinitelyZero(binary->getOperand(1), rightVisited);
        if (leftZero && rightZero) {
          return false;
        }
        if (leftZero) {
          return exitValueLowByteReachesNonPrimaryBoundary(
              binary->getOperand(1), owner, primary, depth, visitedValues);
        }
        if (rightZero) {
          return exitValueLowByteReachesNonPrimaryBoundary(
              binary->getOperand(0), owner, primary, depth, visitedValues);
        }
        return exitValueLowByteReachesNonPrimaryBoundary(
                   binary->getOperand(0), owner, primary, depth,
                   visitedValues) ||
               exitValueLowByteReachesNonPrimaryBoundary(
                   binary->getOperand(1), owner, primary, depth,
                   visitedValues);
      }
      case llvm::Instruction::And:
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
          unsigned width = valueBitWidth(value);
          llvm::APInt mask = normalize(constant->getValue(), width);
          if ((mask & llvm::APInt::getLowBitsSet(
                          width, std::min(width, 8u)))
                  .isZero()) {
            return false;
          }
          return exitValueLowByteReachesNonPrimaryBoundary(
              binary->getOperand(0), owner, primary, depth, visitedValues);
        }
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
          unsigned width = valueBitWidth(value);
          llvm::APInt mask = normalize(constant->getValue(), width);
          if ((mask & llvm::APInt::getLowBitsSet(
                          width, std::min(width, 8u)))
                  .isZero()) {
            return false;
          }
          return exitValueLowByteReachesNonPrimaryBoundary(
              binary->getOperand(1), owner, primary, depth, visitedValues);
        }
        return exitValueLowByteReachesNonPrimaryBoundary(
                   binary->getOperand(0), owner, primary, depth,
                   visitedValues) ||
               exitValueLowByteReachesNonPrimaryBoundary(
                   binary->getOperand(1), owner, primary, depth,
                   visitedValues);
      case llvm::Instruction::LShr:
        return exitValueLowByteReachesNonPrimaryBoundary(
            binary->getOperand(0), owner, primary, depth, visitedValues);
      case llvm::Instruction::Shl: {
        auto *shift = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (shift != nullptr && shift->getLimitedValue() >= 8) {
          return false;
        }
        return exitValueLowByteReachesNonPrimaryBoundary(
            binary->getOperand(0), owner, primary, depth, visitedValues);
      }
      default:
        return false;
      }
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(value);
    if (call == nullptr) {
      return false;
    }
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*call);
    if (!boundary) {
      return false;
    }
    if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
      return boundary->Global != primary;
    }
    if (boundary->Kind != NativeRegisterBoundaryKind::CallOut) {
      return false;
    }
    return boundary->Global != primary;
  }

  // 寄存器 reg 在 owner 中是否具有“低字节本地定值、高位仍是未初始化入口”
  // 的形状：入口低字节从未被读、入口 [8:32) 确实被读且仍可能原样到达出口。
  // 对 ABI 输入寄存器还要额外要求入口 [8:32) 仍可能到达出口，拒绝全 32 位
  // 改写或全 64 位保留的真 ABI 参数形状。
  bool isUninitializedUpperEntryRegister(llvm::Function &owner,
                                         llvm::GlobalVariable *reg,
                                         llvm::GlobalVariable *primary) const {
    if (reg == nullptr || primary == nullptr) {
      return false;
    }
    std::string unitName = unitNameForGlobal(reg);
    if (unitName.empty() || Ignored.count(unitName) != 0 ||
        isSegmentBaseUnit(unitName)) {
      return false;
    }
    auto widthIt = Widths.find(reg);
    if (widthIt == Widths.end() || widthIt->second < 32) {
      return false;
    }
    const SummaryRegisterFact *fact = factFor(&owner, reg);
    if (fact == nullptr) {
      return false;
    }
    unsigned width = widthIt->second;
    llvm::APInt rawUse = normalize(
        fact->RawMayUseEntryMask.getBitWidth() != 0
            ? fact->RawMayUseEntryMask
            : fact->MayUseEntryMask,
        width);
    llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
    llvm::APInt lowByte = rangeMask(width, 0, 8);
    llvm::APInt upperTo32 = rangeMask(width, 8, 24);
    if (!(rawUse & lowByte).isZero() || (rawUse & upperTo32).isZero() ||
        !(mayEntry & lowByte).isZero()) {
      return false;
    }
    if (reg != primary && Abi.Inputs.count(unitName) != 0 &&
        (mayEntry & upperTo32).isZero()) {
      return false;
    }
    return true;
  }

  // callee 是否能证明没有真正的整型返回值：外部声明只认已知 void/noreturn
  // 原型；内部 callee 必须可能改写 [8:32)，且有任一 void 证据（低字节入口
  // 原样保留、全部低字节出口只来自 void/入口、或任一低字节出口来自已知
  // void clobber）。
  bool isProvenVoidReturnCallee(llvm::Function *callee,
                                llvm::GlobalVariable *primary) {
    if (callee == nullptr || primary == nullptr) {
      return false;
    }
    if (callee->isDeclaration()) {
      if (Prototypes == nullptr) {
        return false;
      }
      const NativeExternalPrototype *prototype =
          lookupNativeExternalPrototype(*Prototypes, callee->getName());
      return prototype != nullptr &&
             (prototype->MaxReturnRegisters == 0 || prototype->NoReturn);
    }
    auto widthIt = Widths.find(primary);
    if (widthIt == Widths.end() || widthIt->second < 32) {
      return false;
    }
    unsigned width = widthIt->second;
    const SummaryRegisterFact *fact = factFor(callee, primary);
    if (fact == nullptr) {
      return false;
    }
    llvm::APInt defined = normalize(fact->MayBeDefinedMask, width);
    if ((defined & rangeMask(width, 8, 24)).isZero()) {
      return false;
    }
    llvm::APInt lowByte = rangeMask(width, 0, 8);
    llvm::APInt rawUse = normalize(
        fact->RawMayUseEntryMask.getBitWidth() != 0
            ? fact->RawMayUseEntryMask
            : fact->MayUseEntryMask,
        width);
    llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
    if ((rawUse & lowByte).isZero() && (mayEntry & lowByte) == lowByte) {
      return true;
    }
    std::set<const llvm::Function *> onlyVoidVisited;
    if (exitRegisterHasOnlyVoidOrEntrySources(*callee, primary,
                                              onlyVoidVisited)) {
      return true;
    }
    std::set<const llvm::Function *> anyVoidVisited;
    if (exitRegisterHasAnyKnownVoidClobberPath(*callee, primary,
                                               anyVoidVisited)) {
      return true;
    }
    return false;
  }

  enum class ExitBitsTraversalMode {
    StrictCollectUninitializedUpper,
    ConservativeReachWitnessEntry,
    StrictReachVoidCalleeClobber,
    ConservativeReachVoidOrPrimaryEntry,
  };

  struct ExitBitsWorkItem {
    llvm::Value *Value = nullptr;
    llvm::APInt Mask;
    llvm::Function *Owner = nullptr;
    unsigned Depth = 0;
    std::vector<llvm::Function *> CallStack;
  };

  // 判据 C 泛化与 void callee clobber 判据共用的反向位传播引擎。严格方向
  // 只沿位保留/重组指令精确传播并收集 witness（或命中 void clobber）；
  // 保守方向对非位运算向所有整型操作数传播全掩码，预算耗尽、深度超限或
  // 调用环一律保守返回 true。内部 call_out(@primary) 按 callee 的
  // MayBeDefinedMask 把 placed 拆为透传位（回溯调用前的值）与定值位
  // （递归进入 callee 出口），调用栈深度上限 6、单次 worklist 预算 1024。
  bool traverseExitValueBits(
      ExitBitsTraversalMode mode, llvm::GlobalVariable *primary,
      llvm::Function *witnessFunction, llvm::GlobalVariable *witnessRegister,
      llvm::SmallVector<ExitBitsWorkItem, 32> &worklist,
      std::set<std::pair<llvm::Function *, llvm::GlobalVariable *>> &witnesses,
      bool &foundVoidCalleeClobber) {
    bool conservative =
        mode == ExitBitsTraversalMode::ConservativeReachWitnessEntry ||
        mode == ExitBitsTraversalMode::ConservativeReachVoidOrPrimaryEntry;
    auto primaryWidthIt = Widths.find(primary);
    if (primaryWidthIt == Widths.end() || primaryWidthIt->second == 0) {
      return conservative;
    }
    unsigned primaryWidth = primaryWidthIt->second;
    llvm::APInt primaryUpperTo32 = rangeMask(primaryWidth, 8, 24);
    llvm::DenseMap<llvm::Value *, llvm::APInt> visited;
    std::map<llvm::Function *, bool> voidCalleeCache;
    auto provenVoidCallee = [&](llvm::Function *callee) -> bool {
      auto cacheIt = voidCalleeCache.find(callee);
      if (cacheIt != voidCalleeCache.end()) {
        return cacheIt->second;
      }
      bool result = isProvenVoidReturnCallee(callee, primary);
      voidCalleeCache.emplace(callee, result);
      return result;
    };
    auto placedInRegister =
        [](const llvm::APInt &bits,
           const NativeRegisterBoundaryInfo &boundary, unsigned registerWidth) {
          llvm::APInt placed =
              bits.zextOrTrunc(boundary.BitWidth).zextOrTrunc(registerWidth);
          if (boundary.BitOffset >= registerWidth) {
            return llvm::APInt(registerWidth, 0);
          }
          return placed.shl(static_cast<unsigned>(boundary.BitOffset));
        };
    auto sliceRegisterMask =
        [](const llvm::APInt &registerMask,
           const NativeRegisterBoundaryInfo &boundary) {
          return registerMask
              .lshr(static_cast<unsigned>(boundary.BitOffset))
              .zextOrTrunc(boundary.BitWidth);
        };
    auto enqueue = [&](llvm::Value *value, const llvm::APInt &bits,
                       llvm::Function *owner, unsigned depth,
                       const std::vector<llvm::Function *> &callStack) {
      if (value == nullptr || owner == nullptr || bits.getBitWidth() == 0) {
        return;
      }
      unsigned width = valueBitWidth(value);
      if (width == 0) {
        return;
      }
      llvm::APInt converted = bits.zextOrTrunc(width);
      if (!converted.isZero()) {
        worklist.push_back(
            ExitBitsWorkItem{value, converted, owner, depth, callStack});
      }
    };
    unsigned budget = 1024;
    while (!worklist.empty()) {
      if (budget == 0) {
        return conservative;
      }
      --budget;
      ExitBitsWorkItem item = worklist.pop_back_val();
      llvm::Value *value = item.Value;
      llvm::Function *owner = item.Owner;
      if (value == nullptr || owner == nullptr) {
        continue;
      }
      unsigned width = valueBitWidth(value);
      if (width == 0) {
        continue;
      }
      llvm::APInt mask = normalize(item.Mask, width);
      if (mask.isZero()) {
        continue;
      }
      auto insertion = visited.try_emplace(value, mask);
      if (!insertion.second) {
        llvm::APInt merged = insertion.first->second | mask;
        if (merged == insertion.first->second) {
          continue;
        }
        insertion.first->second = merged;
        mask = merged;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallInst>(value)) {
        std::optional<NativeRegisterBoundaryInfo> boundary =
            parseNativeRegisterBoundary(*call);
        if (boundary && boundary->Kind == NativeRegisterBoundaryKind::Entry) {
          if (mode == ExitBitsTraversalMode::StrictCollectUninitializedUpper) {
            unsigned registerWidth = 0;
            auto regWidthIt = Widths.find(boundary->Global);
            if (regWidthIt != Widths.end()) {
              registerWidth = regWidthIt->second;
            } else {
              registerWidth = static_cast<unsigned>(boundary->BitOffset +
                                                    boundary->BitWidth);
            }
            if (registerWidth != 0 && boundary->Global != nullptr) {
              llvm::APInt placed =
                  placedInRegister(mask, *boundary, registerWidth);
              llvm::APInt upper = rangeMask(registerWidth, 8, 24);
              if (!(placed & upper).isZero() &&
                  isUninitializedUpperEntryRegister(*owner, boundary->Global,
                                                    primary)) {
                witnesses.insert({owner, boundary->Global});
              }
            }
          } else if (mode ==
                     ExitBitsTraversalMode::ConservativeReachWitnessEntry) {
            if (owner == witnessFunction &&
                boundary->Global == witnessRegister) {
              return true;
            }
          } else if (mode == ExitBitsTraversalMode::
                                 ConservativeReachVoidOrPrimaryEntry) {
            if (boundary->Global == primary) {
              return true;
            }
          }
          continue;
        }
        if (boundary &&
            boundary->Kind == NativeRegisterBoundaryKind::CallOut) {
          if (boundary->Global != primary) {
            if (conservative) {
              enqueue(boundary->Value, mask, owner, item.Depth,
                      item.CallStack);
            }
            continue;
          }
          llvm::CallBase *callOwner = ownerOf(*call, *boundary);
          bool ownerKnown = callOwner != nullptr &&
                            callOwner->getFunction() == owner;
          llvm::Function *callee =
              ownerKnown ? callOwner->getCalledFunction() : nullptr;
          if ((mode == ExitBitsTraversalMode::StrictReachVoidCalleeClobber ||
               mode ==
                   ExitBitsTraversalMode::ConservativeReachVoidOrPrimaryEntry) &&
              ownerKnown && provenVoidCallee(callee)) {
            if (mode ==
                ExitBitsTraversalMode::ConservativeReachVoidOrPrimaryEntry) {
              return true;
            }
            llvm::APInt placed =
                placedInRegister(mask, *boundary, primaryWidth);
            if (!(placed & primaryUpperTo32).isZero()) {
              foundVoidCalleeClobber = true;
            }
            continue;
          }
          if (!ownerKnown || callee == nullptr || callee->isDeclaration()) {
            if (conservative) {
              return true;
            }
            continue;
          }
          const SummaryRegisterFact *calleeFact = factFor(callee, primary);
          if (calleeFact == nullptr) {
            if (conservative) {
              return true;
            }
            continue;
          }
          llvm::APInt placed = placedInRegister(mask, *boundary, primaryWidth);
          llvm::APInt defined =
              normalize(calleeFact->MayBeDefinedMask, primaryWidth);
          llvm::APInt passthroughBits = placed & ~defined;
          llvm::APInt definedBits = placed & defined;
          if (!passthroughBits.isZero()) {
            enqueue(boundary->Value, sliceRegisterMask(passthroughBits, *boundary),
                    owner, item.Depth, item.CallStack);
          }
          if (!definedBits.isZero()) {
            bool cycle = std::find(item.CallStack.begin(),
                                   item.CallStack.end(), callee) !=
                         item.CallStack.end();
            if (item.Depth >= 6 || cycle) {
              if (conservative) {
                return true;
              }
            } else {
              auto exitsIt = ExitNodes.find(callee);
              if (exitsIt != ExitNodes.end()) {
                std::vector<llvm::Function *> newStack = item.CallStack;
                newStack.push_back(callee);
                for (llvm::CallInst *node : exitsIt->second) {
                  std::optional<NativeRegisterBoundaryInfo> exitBoundary =
                      parseNativeRegisterBoundary(*node);
                  if (!exitBoundary ||
                      exitBoundary->Global != primary ||
                      exitBoundary->BitWidth == 0) {
                    continue;
                  }
                  llvm::APInt nodeMask =
                      rangeMask(primaryWidth, exitBoundary->BitOffset,
                                exitBoundary->BitWidth) &
                      definedBits;
                  if (nodeMask.isZero()) {
                    continue;
                  }
                  enqueue(exitBoundary->Value,
                          sliceRegisterMask(nodeMask, *exitBoundary), callee,
                          item.Depth + 1, newStack);
                }
              }
            }
          }
          continue;
        }
        if (!conservative) {
          continue;
        }
        // 保守方向：其他边界/非边界调用落到下面的通用操作数传播。
      }
      if (llvm::isa<llvm::Constant>(value)) {
        continue;
      }
      auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
      if (inst == nullptr) {
        continue;
      }
      bool handled = false;
      if (auto *cast = llvm::dyn_cast<llvm::TruncInst>(inst)) {
        unsigned sourceWidth = valueBitWidth(cast->getOperand(0));
        if (sourceWidth != 0) {
          enqueue(cast->getOperand(0), mask.zext(sourceWidth), owner,
                  item.Depth, item.CallStack);
        }
        handled = true;
      } else if (auto *cast = llvm::dyn_cast<llvm::ZExtInst>(inst)) {
        unsigned sourceWidth = valueBitWidth(cast->getOperand(0));
        if (sourceWidth != 0) {
          enqueue(cast->getOperand(0), mask.trunc(sourceWidth), owner,
                  item.Depth, item.CallStack);
        }
        handled = true;
      } else if (auto *cast = llvm::dyn_cast<llvm::SExtInst>(inst)) {
        unsigned sourceWidth = valueBitWidth(cast->getOperand(0));
        if (sourceWidth != 0) {
          llvm::APInt propagated = mask.trunc(sourceWidth);
          if (!(mask & llvm::APInt::getHighBitsSet(width, width - sourceWidth))
                   .isZero()) {
            propagated.setBit(sourceWidth - 1);
          }
          enqueue(cast->getOperand(0), propagated, owner, item.Depth,
                  item.CallStack);
        }
        handled = true;
      } else if (auto *phi = llvm::dyn_cast<llvm::PHINode>(inst)) {
        for (llvm::Value *incoming : phi->incoming_values()) {
          enqueue(incoming, mask, owner, item.Depth, item.CallStack);
        }
        handled = true;
      } else if (auto *select = llvm::dyn_cast<llvm::SelectInst>(inst)) {
        enqueue(select->getTrueValue(), mask, owner, item.Depth,
                item.CallStack);
        enqueue(select->getFalseValue(), mask, owner, item.Depth,
                item.CallStack);
        if (conservative) {
          enqueue(select->getCondition(), fullMaskFor(select->getCondition()),
                  owner, item.Depth, item.CallStack);
        }
        handled = true;
      } else if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst)) {
        switch (binary->getOpcode()) {
        case llvm::Instruction::And:
        case llvm::Instruction::Or:
        case llvm::Instruction::Xor: {
          auto *lhsConstant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
          auto *rhsConstant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
          llvm::ConstantInt *constant =
              lhsConstant != nullptr ? lhsConstant : rhsConstant;
          llvm::Value *other =
              lhsConstant != nullptr ? binary->getOperand(1)
                                     : binary->getOperand(0);
          if (constant != nullptr &&
              binary->getOpcode() != llvm::Instruction::Xor) {
            llvm::APInt constantMask = normalize(constant->getValue(), width);
            llvm::APInt propagated =
                binary->getOpcode() == llvm::Instruction::And
                    ? mask & constantMask
                    : mask & ~constantMask;
            enqueue(other, propagated, owner, item.Depth, item.CallStack);
          } else if (constant != nullptr) {
            enqueue(other, mask, owner, item.Depth, item.CallStack);
          } else {
            enqueue(binary->getOperand(0), mask, owner, item.Depth,
                    item.CallStack);
            enqueue(binary->getOperand(1), mask, owner, item.Depth,
                    item.CallStack);
          }
          handled = true;
          break;
        }
        case llvm::Instruction::Shl:
        case llvm::Instruction::LShr:
        case llvm::Instruction::AShr: {
          auto *shift =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
          if (shift == nullptr) {
            break;
          }
          uint64_t amount = shift->getLimitedValue();
          llvm::APInt propagated;
          bool enqueuePropagated = true;
          if (binary->getOpcode() == llvm::Instruction::Shl) {
            if (amount >= width) {
              enqueuePropagated = false;
            } else {
              propagated = mask.lshr(static_cast<unsigned>(amount));
            }
          } else if (binary->getOpcode() == llvm::Instruction::LShr) {
            if (amount >= width) {
              enqueuePropagated = false;
            } else {
              propagated = mask.shl(static_cast<unsigned>(amount));
            }
          } else {
            if (amount >= width) {
              propagated = llvm::APInt(width, 0);
              propagated.setBit(width - 1);
            } else {
              propagated = mask.shl(static_cast<unsigned>(amount));
              if (amount != 0 &&
                  !(mask &
                    llvm::APInt::getHighBitsSet(
                        width, static_cast<unsigned>(amount)))
                       .isZero()) {
                propagated.setBit(width - 1);
              }
            }
          }
          if (enqueuePropagated) {
            enqueue(binary->getOperand(0), propagated, owner, item.Depth,
                    item.CallStack);
          }
          handled = true;
          break;
        }
        default:
          break;
        }
      }
      if (handled) {
        continue;
      }
      if (!conservative) {
        continue;
      }
      for (llvm::Value *operand : inst->operand_values()) {
        if (operand->getType()->isIntegerTy()) {
          enqueue(operand, fullMaskFor(operand), owner, item.Depth,
                  item.CallStack);
        }
      }
    }
    return false;
  }

  void appendExitBitsWorkItems(
      llvm::Function &function, llvm::GlobalVariable *primary,
      const llvm::APInt &registerMask,
      llvm::SmallVector<ExitBitsWorkItem, 32> &worklist) {
    auto exitsIt = ExitNodes.find(&function);
    if (exitsIt == ExitNodes.end()) {
      return;
    }
    auto widthIt = Widths.find(primary);
    if (widthIt == Widths.end() || widthIt->second == 0) {
      return;
    }
    unsigned width = widthIt->second;
    for (llvm::CallInst *node : exitsIt->second) {
      std::optional<NativeRegisterBoundaryInfo> boundary =
          parseNativeRegisterBoundary(*node);
      if (!boundary || boundary->Global != primary ||
          boundary->BitWidth == 0) {
        continue;
      }
      llvm::APInt nodeMask =
          rangeMask(width, boundary->BitOffset, boundary->BitWidth) &
          registerMask;
      if (nodeMask.isZero()) {
        continue;
      }
      unsigned valueWidth = valueBitWidth(boundary->Value);
      if (valueWidth == 0) {
        continue;
      }
      llvm::APInt slice = nodeMask
                              .lshr(static_cast<unsigned>(boundary->BitOffset))
                              .zextOrTrunc(boundary->BitWidth)
                              .zextOrTrunc(valueWidth);
      if (!slice.isZero()) {
        worklist.push_back(ExitBitsWorkItem{boundary->Value, slice, &function,
                                            0, {&function}});
      }
    }
  }

  // 保守方向：根函数出口低 8 位是否可能到达 witness 的入口位。预算耗尽、
  // 深度超限或调用环一律返回 true；只有完整探索后没有到达才返回 false。
  bool exitLowByteMayReachWitnessEntry(
      llvm::Function &function, llvm::GlobalVariable *primary,
      llvm::Function *witnessFunction, llvm::GlobalVariable *witnessRegister) {
    auto widthIt = Widths.find(primary);
    if (widthIt == Widths.end() || widthIt->second == 0) {
      return true;
    }
    unsigned width = widthIt->second;
    llvm::SmallVector<ExitBitsWorkItem, 32> worklist;
    appendExitBitsWorkItems(function, primary, rangeMask(width, 0, 8),
                            worklist);
    std::set<std::pair<llvm::Function *, llvm::GlobalVariable *>> witnesses;
    bool foundVoidCalleeClobber = false;
    return traverseExitValueBits(
        ExitBitsTraversalMode::ConservativeReachWitnessEntry, primary,
        witnessFunction, witnessRegister, worklist, witnesses,
        foundVoidCalleeClobber);
  }

  // 泛化判据 C：出口 [8:32) 严格到达某个未初始化高位入口（witness），且
  // 对该 witness 保守验证出口低 8 位与 witness 入口无关时，高位只是垃圾。
  bool exitUpperBitsReachUninitializedEntryWithoutLowByte(
      llvm::Function &function, llvm::GlobalVariable *primary) {
    auto widthIt = Widths.find(primary);
    if (widthIt == Widths.end() || widthIt->second < 32) {
      return false;
    }
    unsigned width = widthIt->second;
    llvm::SmallVector<ExitBitsWorkItem, 32> worklist;
    appendExitBitsWorkItems(function, primary, rangeMask(width, 8, 24),
                            worklist);
    std::set<std::pair<llvm::Function *, llvm::GlobalVariable *>> witnesses;
    bool foundVoidCalleeClobber = false;
    traverseExitValueBits(ExitBitsTraversalMode::StrictCollectUninitializedUpper,
                          primary, nullptr, nullptr, worklist, witnesses,
                          foundVoidCalleeClobber);
    if (witnesses.empty()) {
      return false;
    }
    llvm::APInt lowByte = rangeMask(width, 0, 8);
    for (auto &[witnessFunction, witnessRegister] : witnesses) {
      const SummaryRegisterFact *primaryFact =
          factFor(witnessFunction, primary);
      if (primaryFact == nullptr) {
        continue;
      }
      llvm::APInt mayEntryPrimary =
          normalize(primaryFact->MayBeEntryMask, width);
      if (!(mayEntryPrimary & lowByte).isZero()) {
        continue;
      }
      if (!exitLowByteMayReachWitnessEntry(function, primary,
                                           witnessFunction,
                                           witnessRegister)) {
        return true;
      }
    }
    return false;
  }

  // void callee clobber 判据：出口 [8:32) 严格到达已证 void 返回 callee 的
  // call_out(@primary)，且出口低 8 位保守验证不依赖这类 clobber 也不依赖
  // primary.entry 时，高位只是 void clobber 垃圾。
  bool exitUpperBitsReachVoidCalleeClobberWithoutLowByte(
      llvm::Function &function, llvm::GlobalVariable *primary) {
    auto widthIt = Widths.find(primary);
    if (widthIt == Widths.end() || widthIt->second < 32) {
      return false;
    }
    unsigned width = widthIt->second;
    llvm::SmallVector<ExitBitsWorkItem, 32> worklist;
    appendExitBitsWorkItems(function, primary, rangeMask(width, 8, 24),
                            worklist);
    std::set<std::pair<llvm::Function *, llvm::GlobalVariable *>> witnesses;
    bool foundVoidCalleeClobber = false;
    traverseExitValueBits(ExitBitsTraversalMode::StrictReachVoidCalleeClobber,
                          primary, nullptr, nullptr, worklist, witnesses,
                          foundVoidCalleeClobber);
    if (!foundVoidCalleeClobber) {
      return false;
    }
    llvm::SmallVector<ExitBitsWorkItem, 32> lowWorklist;
    appendExitBitsWorkItems(function, primary, rangeMask(width, 0, 8),
                            lowWorklist);
    return !traverseExitValueBits(
        ExitBitsTraversalMode::ConservativeReachVoidOrPrimaryEntry, primary,
        nullptr, nullptr, lowWorklist, witnesses, foundVoidCalleeClobber);
  }

  // 判据 B 扩展：根函数出口 [8:32) 到达某次调用的非主整型输出寄存器
  // （boundary->Global != global，例如 RDX）的 call_out，且该调用可能改写
  // 其高位；同时低 8 位完全不依赖非主 Entry/CallOut，入口 MayBeEntry 的
  // 低字节也为 0。此时高位只是调用后 clobber 垃圾，返回活跃性收窄到 i8。
  bool exitUpperBitsReachNonPrimaryIntegerCallClobber(
      llvm::Function &function, llvm::GlobalVariable *global,
      std::set<const llvm::Function *> &visitedFunctions) {
    auto exitsIt = ExitNodes.find(&function);
    if (exitsIt == ExitNodes.end()) {
      return false;
    }
    bool foundUpperClobber = false;
    for (llvm::CallInst *node : exitsIt->second) {
      std::optional<NativeRegisterBoundaryInfo> boundary =
          parseNativeRegisterBoundary(*node);
      if (!boundary || boundary->Global != global ||
          boundary->BitWidth == 0) {
        continue;
      }
      if (boundary->BitOffset >= 32 ||
          boundary->BitOffset + boundary->BitWidth <= 8) {
        continue;
      }
      std::set<const llvm::Value *> visitedValues;
      if (exitValueReachesNonPrimaryIntegerCallOut(
              boundary->Value, function, global, /*depth=*/0,
              visitedValues)) {
        foundUpperClobber = true;
        break;
      }
    }
    if (!foundUpperClobber) {
      return false;
    }
    for (llvm::CallInst *node : exitsIt->second) {
      std::optional<NativeRegisterBoundaryInfo> boundary =
          parseNativeRegisterBoundary(*node);
      if (!boundary || boundary->Global != global ||
          boundary->BitWidth == 0 || boundary->BitOffset >= 8) {
        continue;
      }
      std::set<const llvm::Value *> visitedValues;
      if (exitValueLowByteReachesNonPrimaryBoundary(
              boundary->Value, function, global, /*depth=*/0,
              visitedValues)) {
        return false;
      }
    }
    (void)visitedFunctions;
    return true;
  }


  bool exitValueHasAnyKnownVoidClobber(
      llvm::Value *value, llvm::Function &function,
      llvm::GlobalVariable *global,
      std::set<const llvm::Value *> &visitedValues,
      std::set<const llvm::Function *> &visitedFunctions,
      unsigned depth = 0) {
    if (value == nullptr || depth >= 6 ||
        !visitedValues.insert(value).second) {
      return false;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      return exitValueHasAnyKnownVoidClobber(
          cast->getOperand(0), function, global, visitedValues,
          visitedFunctions, depth);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        if (exitValueHasAnyKnownVoidClobber(
                incoming, function, global, visitedValues, visitedFunctions,
                depth)) {
          return true;
        }
      }
      return false;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return exitValueHasAnyKnownVoidClobber(
                 select->getTrueValue(), function, global, visitedValues,
                 visitedFunctions, depth) ||
             exitValueHasAnyKnownVoidClobber(
                 select->getFalseValue(), function, global, visitedValues,
                 visitedFunctions, depth);
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::Or: {
        std::set<const llvm::Value *> leftVisited;
        std::set<const llvm::Value *> rightVisited;
        bool leftZero =
            valueLowByteDefinitelyZero(binary->getOperand(0), leftVisited);
        bool rightZero =
            valueLowByteDefinitelyZero(binary->getOperand(1), rightVisited);
        if (leftZero && rightZero) {
          return false;
        }
        if (leftZero) {
          return exitValueHasAnyKnownVoidClobber(
              binary->getOperand(1), function, global, visitedValues,
              visitedFunctions, depth);
        }
        if (rightZero) {
          return exitValueHasAnyKnownVoidClobber(
              binary->getOperand(0), function, global, visitedValues,
              visitedFunctions, depth);
        }
        return false;
      }
      case llvm::Instruction::And:
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
          unsigned width = valueBitWidth(value);
          llvm::APInt mask = normalize(constant->getValue(), width);
          if ((mask & llvm::APInt::getLowBitsSet(width, std::min(width, 8u))) !=
              llvm::APInt::getLowBitsSet(width, std::min(width, 8u))) {
            return false;
          }
          return exitValueHasAnyKnownVoidClobber(
              binary->getOperand(0), function, global, visitedValues,
              visitedFunctions, depth);
        }
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
          unsigned width = valueBitWidth(value);
          llvm::APInt mask = normalize(constant->getValue(), width);
          if ((mask & llvm::APInt::getLowBitsSet(width, std::min(width, 8u))) !=
              llvm::APInt::getLowBitsSet(width, std::min(width, 8u))) {
            return false;
          }
          return exitValueHasAnyKnownVoidClobber(
              binary->getOperand(1), function, global, visitedValues,
              visitedFunctions, depth);
        }
        return false;
      default:
        return false;
      }
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(value);
    if (call == nullptr) {
      return false;
    }
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*call);
    if (!boundary) {
      return false;
    }
    if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
      return false;
    }
    if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
        boundary->Global != global) {
      return false;
    }
    llvm::CallBase *callOwner = ownerOf(*call, *boundary);
    if (callOwner == nullptr || callOwner->getFunction() != &function) {
      return false;
    }
    llvm::Function *callee = callOwner->getCalledFunction();
    if (callee == nullptr) {
      // 间接调用点的显式 returns 未包含该寄存器低字节（含 returns: []）时，
      // 它对该寄存器只是已知 clobber，不是返回值。
      auto widthIt = Widths.find(global);
      if (widthIt == Widths.end()) {
        return false;
      }
      unsigned width = widthIt->second;
      if (std::optional<llvm::APInt> hintMask =
              indirectCallHintReturnMask(callOwner, global, width)) {
        llvm::APInt lowByte =
            llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
        return (normalize(*hintMask, width) & lowByte).isZero();
      }
      // 未给提示的间接调用可能写返回值，不能当作已知 void clobber。
      return false;
    }
    if (callee->isDeclaration()) {
      if (Prototypes == nullptr) {
        return false;
      }
      const NativeExternalPrototype *prototype =
          lookupNativeExternalPrototype(*Prototypes, callee->getName());
      return prototype != nullptr &&
             (prototype->MaxReturnRegisters == 0 || prototype->NoReturn);
    }
    const SummaryRegisterFact *calleeFact =
        factFor(callee, global);
    if (calleeFact == nullptr) {
      return false;
    }
    unsigned width = Widths.at(global);
    llvm::APInt defined = normalize(calleeFact->MayBeDefinedMask, width);
    if ((defined & llvm::APInt::getLowBitsSet(width, std::min(width, 8u)))
            .isZero()) {
      // callee 不改写该寄存器的低字节：call_out 是透传，clobber 判断必须
      // 回到调用前的值，不能把“保留寄存器”误当成 known-void clobber。
      return exitValueHasAnyKnownVoidClobber(
          boundary->Value, function, global, visitedValues, visitedFunctions,
          depth + 1);
    }
    // callee 可能改写低字节：递归检查 callee 的任意正常出口是否只来自已知
    // void clobber。这里必须用 AnyKnownVoidClobberPath，而不是要求 callee
    // 的全部出口都只有 void/入口来源；后者会被同一 callee 里“早退返回
    // 常量”的路径错误否决。
    return exitRegisterHasAnyKnownVoidClobberPath(*callee, global,
                                                  visitedFunctions,
                                                  depth + 1);
  }

  bool exitRegisterHasAnyKnownVoidClobberPath(
      llvm::Function &function, llvm::GlobalVariable *global,
      std::set<const llvm::Function *> &visitedFunctions,
      unsigned depth = 0) {
    if (depth >= 6 || !visitedFunctions.insert(&function).second) {
      return false;
    }
    struct EraseOnReturn {
      std::set<const llvm::Function *> &Visited;
      const llvm::Function *Key;
      ~EraseOnReturn() { Visited.erase(Key); }
    } eraseOnReturn{visitedFunctions, &function};
    auto exitsIt = ExitNodes.find(&function);
    if (exitsIt == ExitNodes.end()) {
      return false;
    }
    for (llvm::CallInst *node : exitsIt->second) {
      std::optional<NativeRegisterBoundaryInfo> boundary =
          parseNativeRegisterBoundary(*node);
      if (!boundary || boundary->Global != global ||
          boundary->BitWidth == 0 || boundary->BitOffset >= 8) {
        continue;
      }
      std::set<const llvm::Value *> visitedValues;
      if (exitValueHasAnyKnownVoidClobber(
              boundary->Value, function, global, visitedValues,
              visitedFunctions, depth)) {
        return true;
      }
    }
    return false;
  }

  // 判断一个出口值最终的来源是否只是“已知 void 外部调用造成的 clobber”或
  // “从未写过的入口值”。用于识别析构 / 清除树这类根函数：它们的出口值不是
  // 真正的返回值。visitedValues 用来截断循环 PHI / 递归调用形成环。
  bool exitValueIsVoidOrEntrySource(
      llvm::Value *value, llvm::Function &function, llvm::GlobalVariable *global,
      std::set<const llvm::Value *> &visitedValues,
      std::set<const llvm::Function *> &visitedFunctions) {
    if (value == nullptr) {
      return false;
    }
    if (!visitedValues.insert(value).second) {
      // 环上回边：循环 PHI 或递归自调。外层至少要有一条非自环来源，否则
      // 单靠回边不能证明出口值来自 void/入口值。
      return true;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      return exitValueIsVoidOrEntrySource(cast->getOperand(0), function, global,
                                          visitedValues, visitedFunctions);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      if (phi->getNumIncomingValues() == 0) {
        return false;
      }
      for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
        if (!exitValueIsVoidOrEntrySource(phi->getIncomingValue(index),
                                          function, global, visitedValues,
                                          visitedFunctions)) {
          return false;
        }
      }
      return true;
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(value);
    if (call == nullptr) {
      // ConstantInt / Add / Load 等真实计算值：不是 void/入口来源。
      return false;
    }
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*call);
    if (!boundary) {
      return false;
    }
    if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
      return boundary->Global == global;
    }
    if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
        boundary->Global != global) {
      return false;
    }
    llvm::CallBase *owner = ownerOf(*call, *boundary);
    if (owner == nullptr || owner->getFunction() != &function) {
      return false;
    }
    llvm::Function *callee = owner->getCalledFunction();
    if (callee == nullptr) {
      auto widthIt = Widths.find(global);
      if (widthIt == Widths.end()) {
        return false;
      }
      unsigned width = widthIt->second;
      if (std::optional<llvm::APInt> hintMask =
              indirectCallHintReturnMask(owner, global, width)) {
        llvm::APInt lowByte =
            llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
        return (normalize(*hintMask, width) & lowByte).isZero();
      }
      // 未给提示的间接尾调用可能真的写返回值，保守地不认定。
      return false;
    }
    if (callee->isDeclaration()) {
      // 只有已知 void / noreturn 外部调用的 clobber 才算；未知外部调用可能
      // 返回一个真正被 caller 观察的值。
      if (Prototypes == nullptr) {
        return false;
      }
      const NativeExternalPrototype *prototype =
          lookupNativeExternalPrototype(*Prototypes, callee->getName());
      return prototype != nullptr &&
             (prototype->MaxReturnRegisters == 0 || prototype->NoReturn);
    }
    const SummaryRegisterFact *fact = factFor(callee, global);
    if (fact == nullptr) {
      return false;
    }
    unsigned width = Widths[global];
    if (normalize(fact->MayBeDefinedMask, width).isZero()) {
      // callee 不改写该寄存器，call_out 透传调用前的值。
      return exitValueIsVoidOrEntrySource(boundary->Value, function, global,
                                          visitedValues, visitedFunctions);
    }
    // callee 可能改写该寄存器：只有 callee 自己的全部低字节出口也只来自
    // void/入口值时才认定。
    return exitRegisterHasOnlyVoidOrEntrySources(*callee, global,
                                                 visitedFunctions);
  }

  // 函数内与 global 的低 8 位 [0, 8) 重叠的全部 exit 节点是否都只来自
  // void/入口值。要求至少一条低字节 exit，且至少一条不是纯自递归的证据，
  // 避免只靠递归回边就得到真值。
  bool exitRegisterHasOnlyVoidOrEntrySources(
      llvm::Function &function, llvm::GlobalVariable *global,
      std::set<const llvm::Function *> &visitedFunctions) {
    if (!visitedFunctions.insert(&function).second) {
      // 自递归（例如 erase_tree 调自身）：由非递归出口决定。
      return true;
    }
    auto exitsIt = ExitNodes.find(&function);
    if (exitsIt == ExitNodes.end()) {
      return false;
    }
    bool hasLowByteExit = false;
    bool hasRealEvidence = false;
    for (llvm::CallInst *node : exitsIt->second) {
      std::optional<NativeRegisterBoundaryInfo> boundary =
          parseNativeRegisterBoundary(*node);
      if (!boundary || boundary->Global != global || boundary->BitWidth == 0 ||
          boundary->BitOffset >= 8) {
        continue;
      }
      hasLowByteExit = true;
      // 直接以本函数为 callee 的尾调用只是自递归回边，不算真实证据。
      bool selfRecursive = false;
      llvm::Value *source = boundary->Value;
      while (auto *cast = llvm::dyn_cast_or_null<llvm::CastInst>(source)) {
        source = cast->getOperand(0);
      }
      if (auto *sourceCall = llvm::dyn_cast_or_null<llvm::CallInst>(source)) {
        if (std::optional<NativeRegisterBoundaryInfo> sourceBoundary =
                parseNativeRegisterBoundary(*sourceCall)) {
          if (sourceBoundary->Kind == NativeRegisterBoundaryKind::CallOut) {
            llvm::CallBase *owner = ownerOf(*sourceCall, *sourceBoundary);
            selfRecursive = owner != nullptr &&
                            owner->getCalledFunction() == &function;
          }
        }
      }
      std::set<const llvm::Value *> visitedValues;
      if (!exitValueIsVoidOrEntrySource(boundary->Value, function, global,
                                        visitedValues, visitedFunctions)) {
        return false;
      }
      if (!selfRecursive) {
        hasRealEvidence = true;
      }    }
    return hasLowByteExit && hasRealEvidence;
  }

  // 判断一个出口值最终的来源是否只是“非 ABI 返回寄存器上的外部调用
  // clobber”或“从未写过的入口值”。调用点拦截的前提（由 processCallOut
  // 保证）是 global 不是 ABI 返回寄存器，因此任何外部调用对该寄存器的
  // CallOut 都只是 clobber，不承载返回值。visitedValues 用来截断循环
  // PHI / 递归调用形成环。
  bool exitValueIsNonAbiClobberOrEntrySource(
      llvm::Value *value, llvm::Function &function, llvm::GlobalVariable *global,
      std::set<const llvm::Value *> &visitedValues,
      std::set<const llvm::Function *> &visitedFunctions) {
    if (value == nullptr) {
      return false;
    }
    if (!visitedValues.insert(value).second) {
      // 环上回边：循环 PHI 或递归自调。外层至少要有一条非自环来源，否则
      // 单靠回边不能证明出口值来自 clobber/入口值。
      return true;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      return exitValueIsNonAbiClobberOrEntrySource(
          cast->getOperand(0), function, global, visitedValues,
          visitedFunctions);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      if (phi->getNumIncomingValues() == 0) {
        return false;
      }
      for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
        if (!exitValueIsNonAbiClobberOrEntrySource(
                phi->getIncomingValue(index), function, global, visitedValues,
                visitedFunctions)) {
          return false;
        }
      }
      return true;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return exitValueIsNonAbiClobberOrEntrySource(
                 select->getTrueValue(), function, global, visitedValues,
                 visitedFunctions) &&
             exitValueIsNonAbiClobberOrEntrySource(
                 select->getFalseValue(), function, global, visitedValues,
                 visitedFunctions);
    }
    if (auto *binaryOperator = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      // 常量右移只是换坐标看同一来源（如高 32 位切片），穿透到 LHS。
      if (binaryOperator->getOpcode() == llvm::Instruction::LShr &&
          llvm::isa<llvm::ConstantInt>(binaryOperator->getOperand(1))) {
        return exitValueIsNonAbiClobberOrEntrySource(
            binaryOperator->getOperand(0), function, global, visitedValues,
            visitedFunctions);
      }
      return false;
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(value);
    if (call == nullptr) {
      // ConstantInt / Add / Load 等真实计算值：不是 clobber/入口来源。
      return false;
    }
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*call);
    if (!boundary) {
      return false;
    }
    if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
      return boundary->Global == global;
    }
    if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
        boundary->Global != global) {
      return false;
    }
    llvm::CallBase *owner = ownerOf(*call, *boundary);
    if (owner == nullptr || owner->getFunction() != &function) {
      return false;
    }
    llvm::Function *callee2 = owner->getCalledFunction();
    if (callee2 == nullptr) {
      auto widthIt = Widths.find(global);
      if (widthIt == Widths.end()) {
        return false;
      }
      unsigned width = widthIt->second;
      if (std::optional<llvm::APInt> hintMask =
              indirectCallHintReturnMask(owner, global, width)) {
        return normalize(*hintMask, width).isZero();
      }
      // 未给提示的间接调用可能真的写返回值，保守地不认定。
      return false;
    }
    if (callee2->isDeclaration()) {
      // 前置已确认 global 非 ABI 输出寄存器，外部调用对该寄存器的
      // CallOut 必为 clobber。
      return true;
    }
    const SummaryRegisterFact *fact = factFor(callee2, global);
    if (fact == nullptr) {
      return false;
    }
    unsigned width = Widths[global];
    if (normalize(fact->MayBeDefinedMask, width).isZero()) {
      // callee2 不改写该寄存器，call_out 透传调用前的值。
      return exitValueIsNonAbiClobberOrEntrySource(
          boundary->Value, function, global, visitedValues, visitedFunctions);
    }
    // callee2 可能改写该寄存器：只有 callee2 自己的全部出口也只来自
    // 非 ABI clobber/入口值时才认定。
    return exitRegisterHasOnlyNonAbiClobberOrEntrySources(
        *callee2, global, visitedFunctions);
  }

  // 函数内与 global 匹配的全部 exit 节点是否都只来自非 ABI clobber 或
  // 入口值。要求至少一条 exit，且至少一条不是纯自递归的证据，避免只靠
  // 递归回边就得到真值。
  bool exitRegisterHasOnlyNonAbiClobberOrEntrySources(
      llvm::Function &function, llvm::GlobalVariable *global,
      std::set<const llvm::Function *> &visitedFunctions) {
    bool topLevel = visitedFunctions.empty();
    std::pair<const llvm::Function *, const llvm::GlobalVariable *> cacheKey{
        &function, global};
    if (topLevel) {
      auto cacheIt = NonAbiClobberExitCache.find(cacheKey);
      if (cacheIt != NonAbiClobberExitCache.end()) {
        return cacheIt->second;
      }
    }
    bool result = false;
    do {
      if (!visitedFunctions.insert(&function).second) {
        // 自递归（例如递归函数调自身）：由非递归出口决定。
        result = true;
        break;
      }
      auto exitsIt = ExitNodes.find(&function);
      if (exitsIt == ExitNodes.end()) {
        break;
      }
      bool hasExit = false;
      bool hasRealEvidence = false;
      bool allSourcesAreClobberOrEntry = true;
      for (llvm::CallInst *node : exitsIt->second) {
        std::optional<NativeRegisterBoundaryInfo> boundary =
            parseNativeRegisterBoundary(*node);
        if (!boundary || boundary->Global != global ||
            boundary->BitWidth == 0) {
          continue;
        }
        hasExit = true;
        // 直接以本函数为 callee 的尾调用只是自递归回边，不算真实证据。
        bool selfRecursive = false;
        llvm::Value *source = boundary->Value;
        while (auto *cast = llvm::dyn_cast_or_null<llvm::CastInst>(source)) {
          source = cast->getOperand(0);
        }
        if (auto *sourceCall = llvm::dyn_cast_or_null<llvm::CallInst>(source)) {
          if (std::optional<NativeRegisterBoundaryInfo> sourceBoundary =
                  parseNativeRegisterBoundary(*sourceCall)) {
            if (sourceBoundary->Kind == NativeRegisterBoundaryKind::CallOut) {
              llvm::CallBase *owner = ownerOf(*sourceCall, *sourceBoundary);
              selfRecursive = owner != nullptr &&
                              owner->getCalledFunction() == &function;
            }
          }
        }
        std::set<const llvm::Value *> visitedValues;
        if (!exitValueIsNonAbiClobberOrEntrySource(
                boundary->Value, function, global, visitedValues,
                visitedFunctions)) {
          allSourcesAreClobberOrEntry = false;
          break;
        }
        if (!selfRecursive) {
          hasRealEvidence = true;
        }
      }
      result = allSourcesAreClobberOrEntry && hasExit && hasRealEvidence;
    } while (false);
    if (topLevel) {
      NonAbiClobberExitCache[cacheKey] = result;
    }
    return result;
  }

  // 顶层无环上下文入口：空 visitedFunctions 同时启用结果缓存。
  bool exitRegisterHasOnlyNonAbiClobberOrEntrySources(
      llvm::Function &function, llvm::GlobalVariable *global) {
    std::set<const llvm::Function *> visitedFunctions;
    return exitRegisterHasOnlyNonAbiClobberOrEntrySources(function, global,
                                                          visitedFunctions);
  }

  bool externalPrototypeReturnsNonFloat(
      const NativeExternalPrototype &prototype) const {
    if (prototype.TypedReturn.has_value()) {
      switch (*prototype.TypedReturn) {
      case NativeExternalPrototype::ValueType::Float:
      case NativeExternalPrototype::ValueType::Double:
      case NativeExternalPrototype::ValueType::LongDouble:
        return false;
      default:
        return true;
      }
    }
    if (prototype.NoReturn || prototype.MaxReturnRegisters == 0) {
      return true;
    }
    if (!prototype.ReturnSlots.empty()) {
      for (const NativeRegisterSlotSpec &spec : prototype.ReturnSlots) {
        llvm::StringRef name = spec.Register;
        if (name.starts_with("XMM") || name.starts_with("YMM") ||
            name.starts_with("ZMM") || name.starts_with("ST")) {
          return false;
        }
      }
      return true;
    }
    // 只有 arity 没有返回值类型的原型：返回值是否浮点未知，保守视为可能。
    return false;
  }

  bool exitValueIsFloatNonFloatClobberOrEntrySource(
      llvm::Value *value, llvm::Function &function,
      llvm::GlobalVariable *global,
      std::set<const llvm::Value *> &visitedValues,
      std::set<const llvm::Function *> &visitedFunctions) {
    if (value == nullptr) {
      return false;
    }
    if (!visitedValues.insert(value).second) {
      return true;
    }
    if (llvm::isa<llvm::Constant>(value)) {
      // 任何常量（包括 0 与 0.0 的位模式）都是本地定值：返回 0.0 的函数
      // 必须保留浮点返回槽。
      return false;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      switch (cast->getOpcode()) {
      case llvm::Instruction::FPToUI:
      case llvm::Instruction::FPToSI:
      case llvm::Instruction::UIToFP:
      case llvm::Instruction::SIToFP:
      case llvm::Instruction::FPTrunc:
      case llvm::Instruction::FPExt:
        return false;
      default:
        break;
      }
      return exitValueIsFloatNonFloatClobberOrEntrySource(
          cast->getOperand(0), function, global, visitedValues,
          visitedFunctions);
    }
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
      return exitValueIsFloatNonFloatClobberOrEntrySource(
          freeze->getOperand(0), function, global, visitedValues,
          visitedFunctions);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      if (phi->getNumIncomingValues() == 0) {
        return false;
      }
      for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
        if (!exitValueIsFloatNonFloatClobberOrEntrySource(
                phi->getIncomingValue(index), function, global, visitedValues,
                visitedFunctions)) {
          return false;
        }
      }
      return true;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return exitValueIsFloatNonFloatClobberOrEntrySource(
                 select->getTrueValue(), function, global, visitedValues,
                 visitedFunctions) &&
             exitValueIsFloatNonFloatClobberOrEntrySource(
                 select->getFalseValue(), function, global, visitedValues,
                 visitedFunctions);
    }
    if (auto *extract = llvm::dyn_cast<llvm::ExtractElementInst>(value)) {
      return exitValueIsFloatNonFloatClobberOrEntrySource(
          extract->getVectorOperand(), function, global, visitedValues,
          visitedFunctions);
    }
    if (auto *insert = llvm::dyn_cast<llvm::InsertElementInst>(value)) {
      llvm::Value *vector = insert->getOperand(0);
      bool vectorOk = llvm::isa<llvm::UndefValue>(vector) ||
                      llvm::isa<llvm::PoisonValue>(vector) ||
                      exitValueIsFloatNonFloatClobberOrEntrySource(
                          vector, function, global, visitedValues,
                          visitedFunctions);
      if (!vectorOk) {
        return false;
      }
      return exitValueIsFloatNonFloatClobberOrEntrySource(
          insert->getOperand(1), function, global, visitedValues,
          visitedFunctions);
    }
    if (auto *shuffle = llvm::dyn_cast<llvm::ShuffleVectorInst>(value)) {
      bool sawSource = false;
      bool allOk = true;
      for (llvm::Value *operand : {shuffle->getOperand(0),
                                   shuffle->getOperand(1)}) {
        if (llvm::isa<llvm::UndefValue>(operand) ||
            llvm::isa<llvm::PoisonValue>(operand)) {
          continue;
        }
        sawSource = true;
        if (!exitValueIsFloatNonFloatClobberOrEntrySource(
                operand, function, global, visitedValues, visitedFunctions)) {
          allOk = false;
          break;
        }
      }
      return sawSource && allOk;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::Or:
      case llvm::Instruction::And:
      case llvm::Instruction::Xor: {
        bool sawSource = false;
        bool allOk = true;
        for (llvm::Value *operand : {binary->getOperand(0),
                                     binary->getOperand(1)}) {
          if (llvm::isa<llvm::Constant>(operand)) {
            continue;
          }
          sawSource = true;
          if (!exitValueIsFloatNonFloatClobberOrEntrySource(
                  operand, function, global, visitedValues,
                  visitedFunctions)) {
            allOk = false;
            break;
          }
        }
        return sawSource && allOk;
      }
      case llvm::Instruction::Shl:
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr:
        // 位移只改变位坐标，不改变数据来源：穿透被移位值。
        if (llvm::isa<llvm::Constant>(binary->getOperand(0))) {
          return false;
        }
        return exitValueIsFloatNonFloatClobberOrEntrySource(
            binary->getOperand(0), function, global, visitedValues,
            visitedFunctions);
      default:
        // FAdd/FSub/FMul/FDiv/FRem/整数算术等都不是纯搬运：视为本地定义。
        return false;
      }
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(value);
    if (call == nullptr) {
      // LoadInst 与其它不可分类指令都视为本地定义。
      return false;
    }
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*call);
    if (!boundary) {
      return false;
    }
    if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
      return boundary->Global == global;
    }
    if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
        boundary->Global != global) {
      return false;
    }
    llvm::CallBase *owner = ownerOf(*call, *boundary);
    if (owner == nullptr || owner->getFunction() != &function) {
      return false;
    }
    llvm::Function *callee = owner->getCalledFunction();
    if (callee == nullptr) {
      // 间接调用可能真的返回浮点值，保守不认定。
      return false;
    }
    if (callee->isDeclaration()) {
      if (Prototypes == nullptr) {
        return false;
      }
      const NativeExternalPrototype *prototype =
          lookupNativeExternalPrototype(*Prototypes, callee->getName());
      if (prototype == nullptr) {
        return false;
      }
      return externalPrototypeReturnsNonFloat(*prototype);
    }
    const SummaryRegisterFact *fact = factFor(callee, global);
    if (fact == nullptr) {
      return false;
    }
    unsigned width = Widths[global];
    llvm::APInt defined = normalize(fact->MayBeDefinedMask, width);
    if (defined.isZero()) {
      // callee 不改写该寄存器，call_out 透传调用前的值。
      return exitValueIsFloatNonFloatClobberOrEntrySource(
          boundary->Value, function, global, visitedValues, visitedFunctions);
    }
    if (!exitFloatRegisterHasOnlyNonFloatClobberOrEntrySources(
            *callee, global, visitedFunctions)) {
      return false;
    }
    llvm::APInt throughBits = llvm::APInt::getAllOnes(width) & ~defined;
    llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
    if (!throughBits.isZero() && !mayEntry.isZero()) {
      if (!exitValueIsFloatNonFloatClobberOrEntrySource(
              boundary->Value, function, global, visitedValues,
              visitedFunctions)) {
        return false;
      }
    }
    return true;
  }

  bool exitFloatRegisterHasOnlyNonFloatClobberOrEntrySources(
      llvm::Function &function, llvm::GlobalVariable *global,
      std::set<const llvm::Function *> &visitedFunctions) {
    bool topLevel = visitedFunctions.empty();
    std::pair<const llvm::Function *, const llvm::GlobalVariable *> cacheKey{
        &function, global};
    if (topLevel) {
      auto cacheIt = ExitFloatOnlyNonFloatClobberCache.find(cacheKey);
      if (cacheIt != ExitFloatOnlyNonFloatClobberCache.end()) {
        return cacheIt->second;
      }
    }
    bool result = true;
    do {
      if (!visitedFunctions.insert(&function).second) {
        // 递归环与 exitRegisterHasOnlyNonAbiClobberOrEntrySources 一致：
        // 回边按 true 保守处理，由非递归出口决定。
        result = true;
        break;
      }
      auto exitsIt = ExitNodes.find(&function);
      if (exitsIt == ExitNodes.end()) {
        // 没有该寄存器的 exit 节点：出口值只能是入口值，允许拦截。
        result = true;
        break;
      }
      bool hasExit = false;
      bool hasRealEvidence = false;
      bool allSourcesAreNonFloatClobberOrEntry = true;
      for (llvm::CallInst *node : exitsIt->second) {
        std::optional<NativeRegisterBoundaryInfo> boundary =
            parseNativeRegisterBoundary(*node);
        if (!boundary || boundary->Global != global ||
            boundary->BitWidth == 0) {
          continue;
        }
        hasExit = true;
        bool selfRecursive = false;
        llvm::Value *source = boundary->Value;
        while (auto *cast =
                   llvm::dyn_cast_or_null<llvm::CastInst>(source)) {
          source = cast->getOperand(0);
        }
        if (auto *sourceCall =
                llvm::dyn_cast_or_null<llvm::CallInst>(source)) {
          if (std::optional<NativeRegisterBoundaryInfo> sourceBoundary =
                  parseNativeRegisterBoundary(*sourceCall)) {
            if (sourceBoundary->Kind == NativeRegisterBoundaryKind::CallOut) {
              llvm::CallBase *owner =
                  ownerOf(*sourceCall, *sourceBoundary);
              selfRecursive =
                  owner != nullptr && owner->getCalledFunction() == &function;
            }
          }
        }
        std::set<const llvm::Value *> visitedValues;
        if (!exitValueIsFloatNonFloatClobberOrEntrySource(
                boundary->Value, function, global, visitedValues,
                visitedFunctions)) {
          allSourcesAreNonFloatClobberOrEntry = false;
          break;
        }
        if (!selfRecursive) {
          hasRealEvidence = true;
        }
      }
      result = !hasExit ||
               (allSourcesAreNonFloatClobberOrEntry && hasRealEvidence);
    } while (false);
    if (topLevel) {
      ExitFloatOnlyNonFloatClobberCache[cacheKey] = result;
    }
    return result;
  }

  bool exitFloatRegisterHasOnlyNonFloatClobberOrEntrySources(
      llvm::Function &function, llvm::GlobalVariable *global) {
    std::set<const llvm::Function *> visitedFunctions;
    return exitFloatRegisterHasOnlyNonFloatClobberOrEntrySources(
        function, global, visitedFunctions);
  }

  // ReturnEntry 单边并入 EntryDemanded 前的边界闭合判据。callee 入口形参
  // 要的位必须在每个内部调用点都有 call_in 通道答得出来；边界两侧不闭合的
  // 位只能留在函数体内的寄存器读/返回槽，不能反向扩入口形参。
  llvm::APInt closedReturnEntryBits(llvm::Function *function,
                                    llvm::GlobalVariable *global,
                                    const SummaryRegisterFact &fact,
                                    const llvm::APInt &bits) {
    unsigned width = Widths.at(global);
    llvm::APInt wanted = normalize(bits, width);
    // Phase 1 的原始结构效应入口读为零：emitLocalCallEvidence 从未给任何
    // 调用点建过该寄存器的 call_in。典型是"一条分支写、一条分支不写"的
    // 返回槽：体内从未读过入口值，返回透传位只是隐式的，不能造入口形参。
    if (wanted.isZero() ||
        normalize(fact.MayUseEntryMask, width).isZero()) {
      return llvm::APInt(width, 0);
    }
    auto callersIt = Callers.find(function);
    if (callersIt == Callers.end()) {
      // 没有内部调用点（顶层/导出函数）：没有需要闭合的调用点侧。
      return wanted;
    }
    for (llvm::CallBase *call : callersIt->second) {
      llvm::APInt covered(width, 0);
      auto insIt = CallIns.find(call);
      if (insIt != CallIns.end()) {
        for (auto &[range, node] : insIt->second) {
          (void)node;
          if (range.Global == global) {
            covered |= rangeMask(width, range.BitOffset, range.BitWidth);
          }
        }
      }
      // 逐位收口：某个调用点答不出的位不单边强扩。原始入口读非零时，
      // call_in range 可能比入口读更宽（低位被读、高位是 ReturnEntry），
      // 只要该 range 在调用点存在覆盖，高位也可以经 ReturnEntry 闭合。
      wanted &= covered;
      if (wanted.isZero()) {
        return wanted;
      }
    }
    return wanted;
  }

  llvm::APInt abiOutputMask(llvm::GlobalVariable *global) const {
    unsigned width = Widths.at(global);
    llvm::APInt mask(width, 0);
    auto addSlot = [&](const AbiFacts::RegisterSlot &slot) {
      for (auto &[candidate, unit] : Units) {
        if (candidate != global || unit.Name != slot.UnitName) {
          continue;
        }
        if (slot.SizeBits != 0) {
          mask |= rangeMask(width, slot.OffsetBits, slot.SizeBits);
        }
        return;
      }
    };
    for (const AbiFacts::RegisterSlot &slot : Abi.IntegerOutputsInOrder) {
      addSlot(slot);
    }
    for (const AbiFacts::RegisterSlot &slot : Abi.FloatOutputsInOrder) {
      addSlot(slot);
    }
    return mask;
  }

  void addLiveOut(llvm::Function *function, llvm::GlobalVariable *global,
                  const llvm::APInt &bits, bool incomingHard = true) {
    unsigned width = Widths.at(global);
    llvm::APInt wanted = normalize(bits, width);
    if (wanted.isZero()) {
      return;
    }
    llvm::APInt &stored = LiveOut[function][global];
    if (stored.getBitWidth() != width) {
      stored = llvm::APInt(width, 0);
    }
    llvm::APInt delta = wanted & ~stored;
    const bool allowHardExit =
        incomingHard &&
        (Options.Sound ||
         Options.PinnedSignatures.count(function->getName().str()) != 0 ||
         Abi.InternalReturnRegisters.count(unitNameForGlobal(global)) != 0 ||
         !abiOutputMask(global).isZero());
    llvm::APInt hardDelta(width, 0);
    llvm::APInt *hardStoredPtr = nullptr;
    if (allowHardExit) {
      llvm::APInt &hardStored = HardLiveOut[function][global];
      if (hardStored.getBitWidth() != width) {
        hardStored = llvm::APInt(width, 0);
      }
      hardDelta = wanted & ~hardStored;
      hardStoredPtr = &hardStored;
    }
    if (delta.isZero() && hardDelta.isZero()) {
      return;
    }
    stored |= delta;
    if (hardStoredPtr != nullptr) {
      *hardStoredPtr |= hardDelta;
    }
    llvm::APInt covered(width, 0);
    auto exitsIt = ExitNodes.find(function);
    if (exitsIt != ExitNodes.end()) {
      for (llvm::CallInst *node : exitsIt->second) {
        std::optional<NativeRegisterBoundaryInfo> info =
            parseNativeRegisterBoundary(*node);
        if (!info || info->Global != global) {
          continue;
        }
        llvm::APInt nodeMask =
            rangeMask(width, info->BitOffset, info->BitWidth);
        covered |= nodeMask;
        llvm::APInt softWant = (delta & ~hardDelta) & nodeMask;
        if (!softWant.isZero()) {
          enqueueWithHardness(info->Value,
                              softWant.lshr(info->BitOffset)
                                  .zextOrTrunc(info->BitWidth),
                              /*hard=*/false);
        }
        llvm::APInt hardWant = hardDelta & nodeMask;
        if (!hardWant.isZero()) {
          enqueueWithHardness(info->Value,
                              hardWant.lshr(info->BitOffset)
                                  .zextOrTrunc(info->BitWidth),
                              /*hard=*/true);
        }
      }
    }
    llvm::APInt uncovered = delta & ~covered;
    if (!uncovered.isZero()) {
      BoundaryRead[function][global] |= uncovered;
    }
    // 返回槽里"可能还是入口值"的位要反向喂回入口（ReturnEntry 闭合）：
    // LiveOut ∩ MayBeEntry ∩ MayBeDefined 的增量就是需要形参承载的位。
    // 但只允许并入边界两侧真正闭合的位：原始入口读为零（Phase 1 没有给
    // 任何调用点建 call_in）时一位都不并入；原始入口读非零时，还要逐位
    // 确认每个内部调用点都有 call_in 覆盖。
    if (!delta.isZero()) {
      if (const SummaryRegisterFact *fact = factFor(function, global)) {
        llvm::APInt canBeEntry =
            normalize(fact->MayBeEntryMask, width) &
            normalize(fact->MayBeDefinedMask, width);
        llvm::APInt returnEntry = closedReturnEntryBits(
            function, global, *fact, stored & canBeEntry);
        if (!returnEntry.isZero()) {
          addEntryDemanded(function, global, returnEntry,
                           /*closedReturnEntry=*/true,
                           /*explicitInterfaceUse=*/false,
                           /*incomingHard=*/false);
        }
      }
    }
  }

  // call_in 的值是否（传递地）依赖调用者自身对同一寄存器的入口值。
  // done 记录本次查询中已完整探索且未找到入口依赖的值，避免 PHI 网上
  // 的兄弟分支重复展开。
  bool valueDependsOnOwnEntry(llvm::Value *value,
                              llvm::GlobalVariable *global, unsigned depth,
                              std::set<const llvm::Value *> &visiting,
                              std::set<const llvm::Value *> &done) {
    if (value == nullptr || depth > 16 || done.count(value) != 0) {
      return false;
    }
    if (!visiting.insert(value).second) {
      return false;
    }
    struct EraseOnReturn {
      std::set<const llvm::Value *> &Visited;
      const llvm::Value *Key;
      ~EraseOnReturn() { Visited.erase(Key); }
    } eraseOnReturn{visiting, value};

    bool depends = false;
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(value)) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*call);
      if (info && info->Global == global) {
        if (info->Kind == NativeRegisterBoundaryKind::Entry) {
          depends = true;
        } else if ((info->Kind == NativeRegisterBoundaryKind::CallIn ||
                    info->Kind == NativeRegisterBoundaryKind::CallOut) &&
                   info->Value != nullptr) {
          // CallOut 同样追踪 pre-call 值：对 Abi.Unaffected 寄存器，中间
          // 调用不定义该寄存器，其 call_out 值仍透传调用前的值（可能即
          // 本函数入口值）。只认 CallIn 会把这类链误判为本地闭合。
          depends = valueDependsOnOwnEntry(info->Value, global, depth + 1,
                                           visiting, done);
        }
      }
    } else if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
      depends = load->getPointerOperand()->stripPointerCasts() == global;
    } else if (auto *inst = llvm::dyn_cast<llvm::Instruction>(value)) {
      for (llvm::Value *operand : inst->operand_values()) {
        if (!llvm::isa<llvm::Constant>(operand) &&
            valueDependsOnOwnEntry(operand, global, depth + 1, visiting,
                                   done)) {
          depends = true;
          break;
        }
      }
    }
    if (!depends) {
      done.insert(value);
    }
    return depends;
  }

  // 防放大闭合护栏（仅 !Sound 时由调用方启用）：沿 Callers 做带记忆化 DFS，
  // 判断把当前函数的 Abi.Unaffected 入口需求提升为 EntryDemanded 后，是否
  // 会被透传到一个无法承接它的 External 调用者。若当前函数本身是
  // External，或任一调用点的 call_in 对该寄存器依赖调用者入口（或缺少
  // call_in 覆盖），且该依赖链能到达 External 调用者，则返回 true。链在
  // 某个 call_in 值完全由本地 SSA 值组成的调用者处闭合时停止。
  // 无非自递归内部调用者的 fn（根函数 / 间接调用回调，如 @llvm.used 中
  // 的 qsort 比较器）同样返回 true：外部/间接调用点不可能为它改签名传
  // Abi.Unaffected 寄存器。
  bool unaffectedParamReachesUnclosableExternal(
      llvm::Function *function, llvm::GlobalVariable *global) {
    if (function == nullptr || global == nullptr) {
      return false;
    }
    std::pair<llvm::Function *, llvm::GlobalVariable *> cacheKey{function,
                                                                  global};
    auto cacheIt = UnaffectedExternalCache.find(cacheKey);
    if (cacheIt != UnaffectedExternalCache.end()) {
      return cacheIt->second;
    }
    auto conventionOf = [this](llvm::Function *fn) {
      return abiConventionFor(*fn, /*abiForAllFunctions=*/false,
                              &Options.ForcedExternalAbiFunctions,
                              &Options.ForcedInternalAbiFunctions);
    };
    bool result = conventionOf(function) == AbiConvention::External;
    if (!result) {
      std::map<llvm::Function *, bool> memo;
      std::set<llvm::Function *> visiting;
      std::function<bool(llvm::Function *)> dfs =
          [&](llvm::Function *fn) -> bool {
        auto memoIt = memo.find(fn);
        if (memoIt != memo.end()) {
          return memoIt->second;
        }
        if (!visiting.insert(fn).second) {
          // 递归环回边：不单独构成 External 证据，外层调用点仍会判定。
          return false;
        }
        bool reaches = false;
        bool sawNonSelfCaller = false;
        auto callersIt = Callers.find(fn);
        if (callersIt != Callers.end()) {
          for (llvm::CallBase *call : callersIt->second) {
            llvm::Function *caller = call->getFunction();
            if (caller == nullptr || caller == fn) {
              continue;
            }
            sawNonSelfCaller = true;
            bool hasCallIn = false;
            bool dependsOnCallerEntry = false;
            auto insIt = CallIns.find(call);
            if (insIt != CallIns.end()) {
              for (auto &[range, node] : insIt->second) {
                if (range.Global != global) {
                  continue;
                }
                hasCallIn = true;
                std::optional<NativeRegisterBoundaryInfo> info =
                    parseNativeRegisterBoundary(*node);
                llvm::Value *value = info ? info->Value : nullptr;
                std::set<const llvm::Value *> visiting;
                std::set<const llvm::Value *> done;
                if (value != nullptr &&
                    valueDependsOnOwnEntry(value, global, /*depth=*/0,
                                           visiting, done)) {
                  dependsOnCallerEntry = true;
                  break;
                }
              }
            }
            // 缺 call_in 覆盖，或 call_in 值依赖调用者自身入口值时继续
            // 向上 DFS；call_in 值完全由调用者本地 SSA 值组成时在此闭合。
            // 注意不能用 MayBeDefinedMask 判闭合：Unaffected 寄存器的该
            // 掩码恒为 0（summary 按 ABI 保证抑制），会误拒所有链路。
            if (!hasCallIn) {
              dependsOnCallerEntry = true;
            }
            if (!dependsOnCallerEntry) {
              continue;
            }
            if (conventionOf(caller) == AbiConvention::External ||
                dfs(caller)) {
              reaches = true;
              break;
            }
          }
        }
        if (callersIt == Callers.end() || !sawNonSelfCaller) {
          // 无内部直接调用者的根函数 / 间接调用回调：没有内部调用点
          // 可以为它补传 Abi.Unaffected 实参，视为不可闭合。
          reaches = true;
        }
        visiting.erase(fn);
        memo[fn] = reaches;
        return reaches;
      };
      result = dfs(function);
    }
    UnaffectedExternalCache[cacheKey] = result;
    return result;
  }

  // ABI 入口是否从 bit 0 开始读取。Phase 1 原始结构效应
  // RawMayUseEntryMask 是未被值层裁剪的入口读集合：真正的入口参数槽
  // （如 RSI/R10 上执行 `and %esi, 0x80000`）入口读从 bit 0 起算，原始
  // 掩码必含 bit 0；而先写低位再读高位的真中段访问（如 RDI 上先写 AL
  // 再读 EAX，或仅 offset > 0 的入口）原始掩码不含 bit 0。该判据与
  // RegisterSignatureSlots 的 rawStartsAtZero 判据一致，保证边界两侧对
  // “是否建形参”的判断不会分叉。
  bool entryReadStartsAtBitZero(
      llvm::GlobalVariable *global,
      const SummaryRegisterFact *fact) const {
    if (global == nullptr || fact == nullptr) {
      return false;
    }
    auto widthIt = Widths.find(global);
    if (widthIt == Widths.end()) {
      return false;
    }
    unsigned width = widthIt->second;
    const llvm::APInt &raw =
        fact->RawMayUseEntryMask.getBitWidth() != 0
            ? fact->RawMayUseEntryMask
            : fact->MayUseEntryMask;
    llvm::APInt rawMask = normalize(raw, width);
    return !rawMask.isZero() && rawMask[0];
  }

  // 该寄存器能否作为 function 的入口参数槽承载稀疏高位需求。判据与
  // RegisterSignatureSlots.cpp 的 shapeForInternalFunction 建形参条件一致：
  //   - ST0/ST1 是 x87 窗口内的调用点垃圾值，不能因
  //     InternalReturnRegisters 中有 ST0 而成为入口形参；
  //   - 遵守 ABI（External）的函数只接受 cspec 标注的 Abi.Inputs；
  //   - 接口可改（Internal）的函数接受 InternalParamRegisters、
  //     InternalReturnRegisters 或 isValueCarryingRegisterName（浮点槽也在
  //     InternalParamRegisters/InternalReturnRegisters 中）；
  //   - 原始结构效应入口读必须从 bit 0 开始，保证 R12[8:32) 与先写 AL
  //     再读 EAX 等真正的中段访问仍被拒绝。
  bool entrySlotAllowsSparseHighBitParam(
      llvm::Function *function, llvm::GlobalVariable *global,
      const SummaryRegisterFact *fact) const {
    if (function == nullptr || global == nullptr) {
      return false;
    }
    std::string name = unitNameForGlobal(global);
    if (name.empty() || name == "ST0" || name == "ST1") {
      return false;
    }
    AbiConvention own = abiConventionFor(
        *function, /*abiForAllFunctions=*/false,
        &Options.ForcedExternalAbiFunctions,
        &Options.ForcedInternalAbiFunctions);
    if (own == AbiConvention::External) {
      if (Abi.Inputs.count(name) == 0) {
        return false;
      }
    } else if (Abi.InternalParamRegisters.count(name) == 0 &&
               Abi.InternalReturnRegisters.count(name) == 0 &&
               !isValueCarryingRegisterName(name)) {
      return false;
    }
    return entryReadStartsAtBitZero(global, fact);
  }

  void addEntryDemanded(llvm::Function *function, llvm::GlobalVariable *global,
                        const llvm::APInt &bits,
                        bool closedReturnEntry = false,
                        bool explicitInterfaceUse = false,
                        bool incomingHard = true) {
    unsigned width = Widths.at(global);
    llvm::APInt wanted = normalize(bits, width);
    if (wanted.isZero()) {
      return;
    }
    // 入口被观察位有两类来源：
    // - 普通入口读：由 Entry 边界节点/实际使用传播过来，只放行原始结构
    //   效应 MayUseEntryMask 里确实被读过的位。MayUseEntry 是前向 effect
    //   分析在原 IR 上算出来的入口读集合，它把 callee-saved 的保存/恢复
    //   （存到栈槽再读回）识别成存储值、不算语义读；局部 SSA 把保存写变回
    //   普通 store 后这些位会重新看起来像"被观察"，必须过滤掉，否则接口里
    //   凭空多出 RBX/RBP/R12-R15 形参。
    // - ReturnEntry 返回透传位：由 addLiveOut 按"原始入口读非零 + 每个内部
    //   调用点都有 call_in 覆盖"逐位闭合后传入，closedReturnEntry=true。
    //   这些位可以超出 MayUseEntryMask 的位级范围（低位被读、高位透传），
    //   但必须已经通过边界两侧闭合验证。
    // - 跨寄存器 Entry 变参尾参：值图显式把另一寄存器的入口值搬进外部 vararg
    //   尾槽时，传进来的位本身就是接口依赖；explicitInterfaceUse=true 不再用
    //   MayUseEntryMask 裁剪（Phase 1 结构效应可能只记录中段/漏掉转发边），
    //   但仍按自然 ABI 宽度从 bit 0 包络后再写 EntryDemanded。
    {
      llvm::APInt &observed = EntryObserved[function][global];
      if (observed.getBitWidth() != width) {
        observed = llvm::APInt(width, 0);
      }
      observed |= wanted;
    }
    const SummaryRegisterFact *fact = factFor(function, global);
    if (fact != nullptr && !closedReturnEntry && !explicitInterfaceUse) {
      // 普通入口读只放行原始结构效应里确实被读过的位。局部 SSA 会给返回槽
      // 的"未写路径"造入口节点（%R.entry），这些位 MayUseEntryMask=0；
      // 若拿 live & canBeEntry 兜底，就会把没有 call_in 通道的返回透传位
      // 从 Entry 节点单边拉成形参。已经在 addLiveOut 里按调用点 call_in
      // 覆盖闭合验证过的 ReturnEntry 位走 closedReturnEntry，不受此限。
      llvm::APInt allowed = normalize(fact->MayUseEntryMask, width);
      wanted &= allowed;
      if (wanted.isZero()) {
        return;
      }
    }
    // 防放大闭合护栏：非 Sound 模式下，Abi.Unaffected 入口需求若沿
    // 调用链到达无法承接的 External 调用者，拒绝提升为 EntryDemanded
    // （EntryObserved 已在上面如实记录）。留在单点内部读，绝不向多个
    // External 调用者放大。closedReturnEntry 已逐调用点闭合验证，不受此限。
    if (!Options.Sound && !closedReturnEntry && function != nullptr &&
        Abi.Unaffected.count(unitNameForGlobal(global)) != 0 &&
        unaffectedParamReachesUnclosableExternal(function, global)) {
      return;
    }
    llvm::APInt &stored = EntryDemanded[function][global];
    if (stored.getBitWidth() != width) {
      stored = llvm::APInt(width, 0);
    }
    llvm::APInt delta = wanted & ~stored;
    const bool allowHardCallIn =
        incomingHard &&
        (Options.Sound ||
         Options.PinnedSignatures.count(function->getName().str()) != 0 ||
         (!closedReturnEntry &&
          Abi.Inputs.count(unitNameForGlobal(global)) != 0));
    llvm::APInt hardDelta(width, 0);
    llvm::APInt *hardStoredPtr = nullptr;
    if (allowHardCallIn) {
      llvm::APInt &hardStored = HardEntryDemanded[function][global];
      if (hardStored.getBitWidth() != width) {
        hardStored = llvm::APInt(width, 0);
      }
      hardDelta = wanted & ~hardStored;
      hardStoredPtr = &hardStored;
    }
    if (delta.isZero() && hardDelta.isZero()) {
      return;
    }
    bool hadLowBit = !(stored & 1).isZero();
    stored |= delta;
    if (hardStoredPtr != nullptr) {
      *hardStoredPtr |= hardDelta;
    }
    bool hasLowBit = !(stored & 1).isZero();
    // 默认（非 sound）模式按 Arch2.md §10.1 的槽位起点约束：入口形参掩码
    // 必须覆盖 bit 0 才会建形参。中段起点（例如 R12[8:32)）只是寄存器内部
    // 的使用位，不是调用者需要在 call_in 上承载的入口形参；把它反向传播
    // 到 caller 会经循环 PHI 拉活 caller 的返回槽，形成正反馈环。
    // EntryObserved 已在上面如实记录，这里只门控向 CallIns 的反向传播。
    // 例外：该寄存器能作为 function 的入口参数槽（按 Phase 3 的
    // convention 规则，见 entrySlotAllowsSparseHighBitParam）且原始入口读
    // 从 bit 0 开始时（如 RSI/R10 上 `and %esi, 0x80000` 只观察 bit 19），
    // 稀疏高位只是真实形参的位级投影，允许其正常传播到 caller call_in；
    // RegisterSignatureSlots 会经 naturalAbiEnvelope 把它收口成从 bit 0 起
    // 的自然宽度形参槽（如 i32）。ST0/ST1、不可作为入口参数槽的寄存器
    // （如遵守 ABI 函数的非输入寄存器）与真正的 offset > 0 中段入口读仍
    // 保持原有门控不变。
    if (!Options.Sound && !hasLowBit) {
      if (!entrySlotAllowsSparseHighBitParam(function, global, fact)) {
        return;
      }
    }
    // 内部 vararg 尾巴里不是本地定义值的透传槽，初始化时因为 caller 还没有
    // 该寄存器的固定入口形参而被延迟观察。现在该寄存器已满足固定形参覆盖
    // 条件（bit 0 已进入形参掩码，或稀疏高位经同一
    // entrySlotAllowsSparseHighBitParam 判定会由 Phase 3 建形参），这些
    // call_in 必须重新进入观察集合。
    auto deferredFnIt = DeferredInternalVarArgCallIns.find(function);
    if (deferredFnIt != DeferredInternalVarArgCallIns.end()) {
      auto deferredIt = deferredFnIt->second.find(global);
      if (deferredIt != deferredFnIt->second.end()) {
        for (llvm::Value *value : deferredIt->second) {
          enqueueWithHardness(value, fullMaskFor(value), /*hard=*/false);
        }
        deferredFnIt->second.erase(deferredIt);
      }
    }
    llvm::APInt propagate = delta;
    // bit 0 是后来才被真正需要时，之前被门控掉的中段位必须一次性补传：
    // 用当前完整的 EntryDemanded（= 有效形参掩码）重新传播，而不是只传
    // 本次新增的 bit 0。
    if (!Options.Sound && !hadLowBit && hasLowBit) {
      propagate = stored;
    }
    // Hard 与 Soft 分开补传：先前以 Soft 进过 EntryDemanded 的位，后来
    // 真正收到 Hard 观察时 delta 为 0 但 hardDelta 非 0，仍要沿 Hard
    // 通道增量补发，不能因为 delta 为空而丢掉这次硬度提升。
    propagate |= hardDelta;
    llvm::APInt hardPropagate(width, 0);
    if (allowHardCallIn && hardStoredPtr != nullptr) {
      hardPropagate = *hardStoredPtr & propagate;
    }
    auto callersIt = Callers.find(function);
    if (callersIt == Callers.end()) {
      return;
    }
    for (llvm::CallBase *call : callersIt->second) {
      llvm::APInt remaining = propagate;
      auto insIt = CallIns.find(call);
      if (insIt != CallIns.end()) {
        for (auto &[range, node] : insIt->second) {
          if (range.Global != global) {
            continue;
          }
          llvm::APInt nodeMask =
              rangeMask(width, range.BitOffset, range.BitWidth);
          llvm::APInt want = remaining & nodeMask;
          if (want.isZero()) {
            continue;
          }
          llvm::APInt wantHard = hardPropagate & nodeMask;
          llvm::APInt wantSoft = want & ~wantHard;
          if (!wantSoft.isZero()) {
            enqueueWithHardness(
                node->getArgOperand(2),
                wantSoft.lshr(range.BitOffset).zextOrTrunc(range.BitWidth),
                /*hard=*/false);
          }
          if (!wantHard.isZero()) {
            enqueueWithHardness(
                node->getArgOperand(2),
                wantHard.lshr(range.BitOffset).zextOrTrunc(range.BitWidth),
                /*hard=*/true);
          }
          remaining &= ~nodeMask;
        }
      }
      if (!remaining.isZero()) {
        ++MissingEntryChannelBits;
        CallsiteFacts[call].MissingEntry[
            unitNameForGlobal(global)] |= remaining;
        if (Options.PrintSummary) {
          llvm::errs() << "demand analysis: missing call_in channel fn="
                       << function->getName() << " reg="
                       << unitNameForGlobal(global) << " bits=0x";
          llvm::SmallVector<char, 32> text;
          remaining.toStringUnsigned(text, 16);
          llvm::errs() << llvm::StringRef(text.data(), text.size()) << "\n";
        }
      }
    }
  }

  // 把 value 的被观察位沿 cast/freeze/phi/select/常量位运算（与 Phase 3
  // appendVarArgTails 接受的跨寄存器 Entry 尾巴同源）传到唯一的 Entry 边界，
  // 合并成源寄存器的位坐标掩码。任一分支追不到 Entry 或来源寄存器不一致时
  // 返回 false；位运算把被观察位掩成 0 时仍返回 true（sourceBits 为空）。
  bool traceCrossRegisterEntryTailValue(
      llvm::Value *value, const llvm::APInt &demandedBits,
      llvm::GlobalVariable *slotGlobal, llvm::GlobalVariable *&source,
      llvm::APInt &sourceBits, std::set<llvm::Value *> &active) {
    if (value == nullptr || !active.insert(value).second) {
      return false;
    }
    struct EraseOnExit {
      std::set<llvm::Value *> &Active;
      llvm::Value *Key;
      ~EraseOnExit() { Active.erase(Key); }
    } eraseOnExit{active, value};

    unsigned width = valueBitWidth(value);
    if (width == 0) {
      return false;
    }
    llvm::APInt bits = normalize(demandedBits, width);
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*call);
      if (!info || info->Kind != NativeRegisterBoundaryKind::Entry ||
          info->Global == nullptr || info->Global == slotGlobal) {
        return false;
      }
      if (source != nullptr && source != info->Global) {
        return false;
      }
      auto widthIt = Widths.find(info->Global);
      if (widthIt == Widths.end() || widthIt->second == 0) {
        return false;
      }
      source = info->Global;
      unsigned regWidth = widthIt->second;
      llvm::APInt placed = bits.zextOrTrunc(regWidth);
      if (info->BitOffset != 0) {
        placed = placed.shl(info->BitOffset);
      }
      sourceBits |= placed.zextOrTrunc(regWidth);
      return true;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      llvm::Value *operand = cast->getOperand(0);
      llvm::APInt operandBits = bits;
      switch (cast->getOpcode()) {
      case llvm::Instruction::Trunc:
      case llvm::Instruction::BitCast:
      case llvm::Instruction::ZExt:
        break;
      case llvm::Instruction::SExt: {
        unsigned srcWidth = valueBitWidth(operand);
        if (srcWidth == 0) {
          return false;
        }
        operandBits = bits.zextOrTrunc(srcWidth);
        llvm::APInt high =
            bits & ~llvm::APInt::getLowBitsSet(bits.getBitWidth(), srcWidth);
        if (!high.isZero()) {
          operandBits |= llvm::APInt::getSignMask(srcWidth);
        }
        break;
      }
      default:
        return false;
      }
      return traceCrossRegisterEntryTailValue(operand, operandBits, slotGlobal,
                                              source, sourceBits, active);
    }
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
      return traceCrossRegisterEntryTailValue(freeze->getOperand(0), bits,
                                              slotGlobal, source, sourceBits,
                                              active);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        if (!traceCrossRegisterEntryTailValue(incoming, bits, slotGlobal,
                                              source, sourceBits, active)) {
          return false;
        }
      }
      return true;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return traceCrossRegisterEntryTailValue(
                 select->getTrueValue(), bits, slotGlobal, source, sourceBits,
                 active) &&
             traceCrossRegisterEntryTailValue(
                 select->getFalseValue(), bits, slotGlobal, source, sourceBits,
                 active);
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      llvm::Value *constantOperand = nullptr;
      if (llvm::isa<llvm::Constant>(binary->getOperand(0))) {
        constantOperand = binary->getOperand(0);
      } else if (llvm::isa<llvm::Constant>(binary->getOperand(1))) {
        constantOperand = binary->getOperand(1);
      }
      if (constantOperand == nullptr) {
        return false;
      }
      llvm::Value *other =
          constantOperand == binary->getOperand(0) ? binary->getOperand(1)
                                                   : binary->getOperand(0);
      if (llvm::isa<llvm::Constant>(other)) {
        return false;
      }
      llvm::APInt operandBits = bits;
      switch (binary->getOpcode()) {
      case llvm::Instruction::And:
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(constantOperand)) {
          operandBits = bits & normalize(constant->getValue(), width);
        }
        break;
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor:
        break;
      case llvm::Instruction::LShr:
        if (auto *shift =
                llvm::dyn_cast<llvm::ConstantInt>(constantOperand)) {
          unsigned amount = static_cast<unsigned>(shift->getLimitedValue());
          unsigned srcWidth = valueBitWidth(other);
          if (srcWidth == 0 || amount >= srcWidth) {
            return false;
          }
          operandBits = bits.shl(amount).zextOrTrunc(srcWidth);
        }
        break;
      case llvm::Instruction::Shl:
        if (auto *shift =
                llvm::dyn_cast<llvm::ConstantInt>(constantOperand)) {
          unsigned amount = static_cast<unsigned>(shift->getLimitedValue());
          if (amount >= bits.getBitWidth()) {
            return false;
          }
          operandBits = bits.lshr(amount);
        }
        break;
      case llvm::Instruction::AShr:
        operandBits = fullMaskFor(other);
        break;
      default:
        return false;
      }
      return traceCrossRegisterEntryTailValue(other, operandBits, slotGlobal,
                                              source, sourceBits, active);
    }
    return false;
  }

  // 外部 vararg 尾巴里的跨寄存器 Entry 值：把值图上的源寄存器依赖按自然
  // ABI 宽度（从 bit 0 包络）显式并入 EntryDemanded，并借现有双向不动点
  // 反传给所有 caller。这样入口形参槽与调用点 call_in 需求都由 Phase 2
  // 统一闭合，不再需要 Phase 3 事后修改 shape.Params。
  void demandCrossRegisterEntryVarArgTail(llvm::Function *function,
                                          llvm::Value *value,
                                          llvm::GlobalVariable *slotGlobal) {
    if (function == nullptr || value == nullptr || slotGlobal == nullptr) {
      return;
    }
    llvm::GlobalVariable *source = nullptr;
    llvm::APInt sourceBits;
    std::set<llvm::Value *> active;
    if (!traceCrossRegisterEntryTailValue(value, fullMaskFor(value),
                                          slotGlobal, source, sourceBits,
                                          active)) {
      return;
    }
    if (source == nullptr || source == slotGlobal) {
      return;
    }
    auto widthIt = Widths.find(source);
    if (widthIt == Widths.end() || widthIt->second == 0) {
      return;
    }
    unsigned regWidth = widthIt->second;
    unsigned activeBits = normalize(sourceBits, regWidth).getActiveBits();
    unsigned envelopeWidth =
        naturalAbiEnvelopeWidth(activeBits, regWidth);
    if (envelopeWidth == 0) {
      return;
    }
    llvm::APInt envelope =
        llvm::APInt::getLowBitsSet(regWidth, envelopeWidth);
    addEntryDemanded(function, source, envelope,
                     /*closedReturnEntry=*/false,
                     /*explicitInterfaceUse=*/true,
                     /*incomingHard=*/false);
  }

  void processCallOut(llvm::CallInst *node,
                      const NativeRegisterBoundaryInfo &info,
                      const llvm::APInt &bits) {
    llvm::Function *caller = node->getFunction();
    unsigned width = Widths.at(info.Global);
    llvm::APInt nodeMask = rangeMask(width, info.BitOffset, info.BitWidth);
    // 统一换到寄存器坐标再和 MayBeDefined / ABI 输出掩码求交。
    // 先扩到寄存器宽度再移位：bits 只有 node 宽度，直接 shl 会把位丢掉。
    llvm::APInt wanted =
        bits.zextOrTrunc(width).shl(info.BitOffset) & nodeMask;
    if (wanted.isZero()) {
      return;
    }
    llvm::APInt &nodeObserved = CallOutObserved[node];
    if (nodeObserved.getBitWidth() != info.BitWidth) {
      nodeObserved = llvm::APInt(info.BitWidth, 0);
    }
    nodeObserved |= bits.zextOrTrunc(info.BitWidth);
    llvm::CallBase *owner = ownerOf(*node, info);
    llvm::Function *callee =
        owner != nullptr ? owner->getCalledFunction() : nullptr;
    const SummaryRegisterFact *calleeFact =
        callee != nullptr ? factFor(callee, info.Global) : nullptr;
    if (callee != nullptr && !callee->isDeclaration() &&
        Facts.count(callee) != 0) {
      llvm::APInt defined(width, 0);
      if (calleeFact != nullptr) {
        defined = normalize(calleeFact->MayBeDefinedMask, width) & nodeMask;
      }
      llvm::APInt writeBits = wanted & defined;
      if (!writeBits.isZero()) {
        const std::string calleeUnitName = unitNameForGlobal(info.Global);
        llvm::APInt hardWriteBits(width, 0);
        auto hardIt = HardDemand.find(node);
        if (hardIt != HardDemand.end()) {
          llvm::APInt hardWanted =
              hardIt->second.zextOrTrunc(width).shl(info.BitOffset) & nodeMask;
          hardWriteBits = writeBits & hardWanted;
        }
        llvm::APInt softOnlyWriteBits = writeBits & ~hardWriteBits;
        llvm::APInt mayEntry =
            calleeFact != nullptr
                ? normalize(calleeFact->MayBeEntryMask, width)
                : llvm::APInt::getAllOnes(width);
        // 与 RegisterSignatureSlots.cpp shapeForInternalFunction 保持同一
        // 返回槽边界：External 约定函数只允许 ABI Outputs /
        // InternalReturnRegisters（含 Unaffected/ST0）作返回槽；非 ABI
        // caller-saved 位在 Phase 3 会被 shape 丢弃，因此 Phase 2 不得把
        // 它们注入 External callee 的 LiveOut，否则会观察其 exit anchor 并
        // 经 processCallOut 反向污染内部 callee 的 LiveOut/Returns。
        const bool calleeIsAbiExternal =
            abiConventionFor(*callee, /*abiForAllFunctions=*/false,
                             &Options.ForcedExternalAbiFunctions,
                             &Options.ForcedInternalAbiFunctions) ==
            AbiConvention::External;
        const bool nonAbiExternalReturn =
            !Options.Sound &&
            calleeIsAbiExternal &&
            Options.PinnedSignatures.count(callee->getName().str()) == 0 &&
            Abi.InternalReturnRegisters.count(calleeUnitName) == 0;
        const bool isTier2NonAbiReturn =
            !Options.Sound &&
            !calleeIsAbiExternal &&
            Options.PinnedSignatures.count(callee->getName().str()) == 0 &&
            Abi.InternalReturnRegisters.count(calleeUnitName) == 0 &&
            abiOutputMask(info.Global).isZero();
        if (isTier2NonAbiReturn) {
          // Tier 2 非 ABI 返回槽准入：只有调用点存在 Hard 语义观察、callee
          // 对这些位是本地 Must-Def、且出口不是纯非 ABI clobber/入口来源时，
          // 才允许注入 callee LiveOut；其余位落 caller 边界读，绝不跨函数
          // 污染或沿 exit 链式传播。
          llvm::APInt allowedTier2 = hardWriteBits & ~mayEntry;
          if (!allowedTier2.isZero() &&
              exitRegisterHasOnlyNonAbiClobberOrEntrySources(*callee,
                                                             info.Global)) {
            allowedTier2.clearAllBits();
          }
          if (!allowedTier2.isZero()) {
            addLiveOut(callee, info.Global, allowedTier2,
                       /*incomingHard=*/false);
            auto boundaryIt = BoundaryRead.find(caller);
            if (boundaryIt != BoundaryRead.end()) {
              auto regIt = boundaryIt->second.find(info.Global);
              if (regIt != boundaryIt->second.end() &&
                  regIt->second.getBitWidth() == width) {
                regIt->second &= ~allowedTier2;
              }
            }
          }
          llvm::APInt blockedBits = writeBits & ~allowedTier2;
          if (!blockedBits.isZero()) {
            BoundaryRead[caller][info.Global] |= blockedBits;
          }
        } else if (nonAbiExternalReturn) {
          BoundaryRead[caller][info.Global] |= writeBits;
        } else if (!Options.Sound &&
                   Options.PinnedSignatures.count(callee->getName().str()) ==
                       0 &&
                   isFloatAbiOutputUnit(Abi, calleeUnitName)) {
          if (exitFloatRegisterHasOnlyNonFloatClobberOrEntrySources(
                  *callee, info.Global)) {
            // 浮点 ABI 输出槽护栏 A：callee 出口只来自入口/已知非浮点
            // 外部 clobber，整段拦截为 caller 边界读，绝不为纯整数函数
            // 伪造浮点返回槽（包括 caller 的 Hard 观察）。
            BoundaryRead[caller][info.Global] |= writeBits;
          } else {
            llvm::APInt allowedSoftFloat =
                softOnlyWriteBits & ~mayEntry;
            llvm::APInt blockedSoftFloat =
                softOnlyWriteBits & mayEntry;
            if (!hardWriteBits.isZero()) {
              addLiveOut(callee, info.Global, hardWriteBits,
                         /*incomingHard=*/true);
            }
            if (!allowedSoftFloat.isZero()) {
              addLiveOut(callee, info.Global, allowedSoftFloat,
                         /*incomingHard=*/false);
            }
            if (!blockedSoftFloat.isZero()) {
              BoundaryRead[caller][info.Global] |= blockedSoftFloat;
            }
            llvm::APInt accepted = hardWriteBits | allowedSoftFloat;
            if (!accepted.isZero()) {
              auto boundaryIt = BoundaryRead.find(caller);
              if (boundaryIt != BoundaryRead.end()) {
                auto regIt = boundaryIt->second.find(info.Global);
                if (regIt != boundaryIt->second.end() &&
                    regIt->second.getBitWidth() == width) {
                  regIt->second &= ~accepted;
                }
              }
            }
          }
        } else {
          // 整数 ABI 输出 / Unaffected / Sound / Pinned：Hard 与 Soft 分开
          // 传递，Soft 观察不会被洗白成 Hard 出口活跃性。
          if (!hardWriteBits.isZero()) {
            addLiveOut(callee, info.Global, hardWriteBits,
                       /*incomingHard=*/true);
          }
          if (!softOnlyWriteBits.isZero()) {
            addLiveOut(callee, info.Global, softOnlyWriteBits,
                       /*incomingHard=*/false);
          }
        }
      }
      llvm::APInt throughBits = wanted & ~defined;
      if (!throughBits.isZero()) {
        enqueueWithHardness(
            info.Value,
            throughBits.lshr(info.BitOffset).zextOrTrunc(info.BitWidth),
            CurrentPropagationHard);
      }
      return;
    }
    // 外部 / 间接 / 缺事实：ABI 输出位由调用返回值承载，其余落边界读。
    llvm::APInt outputMask = abiOutputMask(info.Global) & nodeMask;
    if (callee == nullptr && owner != nullptr) {
      if (std::optional<llvm::APInt> hintMask =
              indirectCallHintReturnMask(owner, info.Global, width)) {
        // 用户显式给出了该间接调用点的返回槽：未列出的位（含 returns: []
        // 的 void 情形）不是返回值，落回 boundary read/clobber。
        outputMask &= *hintMask;
      }
    }
    llvm::APInt outBits = wanted & outputMask;
    if (!outBits.isZero()) {
      llvm::APInt &functionReturn = ExternalReturn[caller][info.Global];
      if (functionReturn.getBitWidth() != width) {
        functionReturn = llvm::APInt(width, 0);
      }
      functionReturn |= outBits;
      if (owner != nullptr) {
        llvm::APInt &callsiteReturn =
            CallsiteFacts[owner].ExternalReturn[unitNameForGlobal(
                info.Global)];
        if (callsiteReturn.getBitWidth() != width) {
          callsiteReturn = llvm::APInt(width, 0);
        }
        callsiteReturn |= outBits;
      }
    }
    llvm::APInt rest = wanted & ~outputMask;
    if (!rest.isZero()) {
      BoundaryRead[caller][info.Global] |= rest;
    }
  }

  // 条件入口读（conditional entry read）containment：默认模式下，对接口可改
  // 的内部函数，若非 ABI caller-saved 临时寄存器的入口边界值只沿某些控制流
  // 路径到达真实观察点（典型：分支菱形后进入 PHI 的派生入臂，或只经 select
  // 单臂被消费），则拒绝把它提升为 EntryDemanded（不建形参、不向 caller
  // 传播 call_in），留给 Phase 3 在局部自然物化为 1 条寄存器读。
  // 纯只读：不修改 IR，仅按 entryNode 缓存结果。
  bool shouldContainConditionalNonAbiEntry(
      llvm::Function &function, llvm::CallInst &entryNode,
      const NativeRegisterBoundaryInfo &info) {
    auto cacheIt = ConditionalNonAbiEntryCache.find(&entryNode);
    if (cacheIt != ConditionalNonAbiEntryCache.end()) {
      return cacheIt->second;
    }
    auto cacheAndReturn = [&](bool result) {
      ConditionalNonAbiEntryCache[&entryNode] = result;
      return result;
    };

    if (Options.Sound) {
      return cacheAndReturn(false);
    }
    if (Options.PinnedSignatures.count(function.getName().str()) != 0) {
      return cacheAndReturn(false);
    }
    if (function.isDeclaration() ||
        abiConventionFor(function, /*abiForAllFunctions=*/false,
                         &Options.ForcedExternalAbiFunctions,
                         &Options.ForcedInternalAbiFunctions) !=
            AbiConvention::Internal ||
        isNativeVarArgFunction(function)) {
      return cacheAndReturn(false);
    }
    const std::string name = unitNameForGlobal(info.Global);
    if (name.empty() || Abi.Inputs.count(name) != 0 ||
        Abi.Unaffected.count(name) != 0 || Abi.Outputs.count(name) != 0 ||
        Abi.InternalReturnRegisters.count(name) != 0 ||
        Widths.find(info.Global) == Widths.end() ||
        !abiOutputMask(info.Global).isZero()) {
      return cacheAndReturn(false);
    }

    using Edge =
        std::pair<const llvm::BasicBlock *, const llvm::BasicBlock *>;
    struct DerivationState {
      bool Derived = false;
      // Direct：所有到达该值的路径上都依赖入口值（无 mixed PHI / select 分叉）。
      bool Direct = false;
      // ThroughSelect：经存在非派生值臂的 select 单臂到达，观察点不产生块/边障碍。
      bool ThroughSelect = false;
      // ThroughPhi：经存在非派生入臂的 PHI 派生入边到达；PendingPhiEdges 是
      // 该值最终到达真实观察点时要提交的候选条件边。
      bool ThroughPhi = false;
      llvm::SmallVector<Edge, 4> PendingPhiEdges;
      bool operator==(const DerivationState &other) const {
        return Derived == other.Derived && Direct == other.Direct &&
               ThroughSelect == other.ThroughSelect &&
               ThroughPhi == other.ThroughPhi &&
               PendingPhiEdges == other.PendingPhiEdges;
      }
    };
    auto directState = []() {
      DerivationState state;
      state.Derived = true;
      state.Direct = true;
      return state;
    };
    auto addEdge = [](llvm::SmallVectorImpl<Edge> &edges, const Edge &edge) {
      if (!llvm::is_contained(edges, edge)) {
        edges.push_back(edge);
        llvm::sort(edges);
      }
    };
    auto mergeEdges = [](llvm::SmallVectorImpl<Edge> &destination,
                         llvm::ArrayRef<Edge> source) {
      for (const Edge &edge : source) {
        if (!llvm::is_contained(destination, edge)) {
          destination.push_back(edge);
        }
      }
      llvm::sort(destination);
    };
    auto isPureValueInstruction = [](const llvm::Instruction &inst) {
      return llvm::isa<llvm::CastInst>(inst) ||
             llvm::isa<llvm::BinaryOperator>(inst) ||
             llvm::isa<llvm::ICmpInst>(inst) ||
             llvm::isa<llvm::FCmpInst>(inst) ||
             llvm::isa<llvm::UnaryOperator>(inst) ||
             llvm::isa<llvm::FreezeInst>(inst) ||
             llvm::isa<llvm::ExtractValueInst>(inst) ||
             llvm::isa<llvm::InsertValueInst>(inst) ||
             llvm::isa<llvm::ExtractElementInst>(inst) ||
             llvm::isa<llvm::InsertElementInst>(inst) ||
             llvm::isa<llvm::ShuffleVectorInst>(inst) ||
             llvm::isa<llvm::GetElementPtrInst>(inst);
    };

    llvm::DenseMap<const llvm::Value *, DerivationState> states;
    llvm::SmallVector<const llvm::Value *, 32> worklist;
    llvm::DenseSet<const llvm::Value *> inWorklist;
    llvm::DenseSet<const llvm::Value *> visited;
    llvm::SmallVector<
        std::pair<const llvm::Value *, const llvm::Instruction *>, 16>
        observations;

    auto stateOf = [&](const llvm::Value *value) -> DerivationState {
      auto it = states.find(value);
      return it == states.end() ? DerivationState{} : it->second;
    };
    auto setState = [&](const llvm::Value *value,
                        const DerivationState &next) -> bool {
      if (!next.Derived) {
        return false;
      }
      auto it = states.find(value);
      if (it == states.end()) {
        states.try_emplace(value, next);
      } else if (it->second == next) {
        return false;
      } else {
        it->second = next;
      }
      if (inWorklist.insert(value).second) {
        worklist.push_back(value);
      }
      return true;
    };
    auto recomputePure = [&](const llvm::Instruction &inst) {
      DerivationState result;
      bool anyDerived = false;
      for (const llvm::Use &operand : inst.operands()) {
        const llvm::Value *operandValue = operand.get();
        if (operandValue == nullptr ||
            llvm::isa<llvm::MetadataAsValue>(operandValue)) {
          continue;
        }
        DerivationState operandState = stateOf(operandValue);
        if (!operandState.Derived) {
          continue;
        }
        anyDerived = true;
        if (operandState.Direct) {
          return directState();
        }
        result.ThroughSelect |= operandState.ThroughSelect;
        result.ThroughPhi |= operandState.ThroughPhi;
        mergeEdges(result.PendingPhiEdges, operandState.PendingPhiEdges);
      }
      if (!anyDerived) {
        return DerivationState{};
      }
      result.Derived = true;
      result.Direct = false;
      return result;
    };
    auto recomputePhi = [&](const llvm::PHINode &phi) {
      const unsigned incomingCount = phi.getNumIncomingValues();
      unsigned derivedCount = 0;
      unsigned directCount = 0;
      DerivationState result;
      llvm::SmallVector<Edge, 8> derivedIncomingEdges;
      for (unsigned index = 0; index < incomingCount; ++index) {
        DerivationState incoming = stateOf(phi.getIncomingValue(index));
        if (!incoming.Derived) {
          continue;
        }
        ++derivedCount;
        if (incoming.Direct) {
          ++directCount;
        }
        result.ThroughSelect |= incoming.ThroughSelect;
        result.ThroughPhi |= incoming.ThroughPhi;
        mergeEdges(result.PendingPhiEdges, incoming.PendingPhiEdges);
        derivedIncomingEdges.emplace_back(phi.getIncomingBlock(index),
                                          phi.getParent());
      }
      if (derivedCount == 0) {
        return DerivationState{};
      }
      if (derivedCount == incomingCount && directCount == incomingCount) {
        return directState();
      }
      result.Derived = true;
      result.Direct = false;
      if (derivedCount < incomingCount) {
        result.ThroughPhi = true;
        for (const Edge &edge : derivedIncomingEdges) {
          addEdge(result.PendingPhiEdges, edge);
        }
      }
      return result;
    };
    auto recomputeSelect = [&](const llvm::SelectInst &select) {
      DerivationState trueState = stateOf(select.getTrueValue());
      DerivationState falseState = stateOf(select.getFalseValue());
      if (!trueState.Derived && !falseState.Derived) {
        return DerivationState{};
      }
      if (trueState.Derived && falseState.Derived) {
        if (trueState.Direct && falseState.Direct) {
          return directState();
        }
        DerivationState result;
        result.Derived = true;
        result.Direct = false;
        result.ThroughSelect =
            trueState.ThroughSelect || falseState.ThroughSelect;
        result.ThroughPhi = trueState.ThroughPhi || falseState.ThroughPhi;
        mergeEdges(result.PendingPhiEdges, trueState.PendingPhiEdges);
        mergeEdges(result.PendingPhiEdges, falseState.PendingPhiEdges);
        if (!result.ThroughSelect && !result.ThroughPhi) {
          result.ThroughSelect = true;
        }
        return result;
      }
      const DerivationState &derivedArm =
          trueState.Derived ? trueState : falseState;
      DerivationState result;
      result.Derived = true;
      result.Direct = false;
      result.ThroughSelect = true;
      result.ThroughPhi = derivedArm.ThroughPhi;
      result.PendingPhiEdges = derivedArm.PendingPhiEdges;
      return result;
    };

    setState(&entryNode, directState());
    visited.insert(&entryNode);
    constexpr size_t kMaxContainmentSteps = 8192;
    size_t containmentSteps = 0;
    while (!worklist.empty()) {
      if (++containmentSteps > kMaxContainmentSteps) {
        return cacheAndReturn(false);
      }
      const llvm::Value *value = worklist.pop_back_val();
      inWorklist.erase(value);
      for (const llvm::Use &use : value->uses()) {
        llvm::Instruction *user =
            llvm::dyn_cast<llvm::Instruction>(use.getUser());
        if (user == nullptr) {
          return cacheAndReturn(false);
        }
        if (visited.find(user) == visited.end()) {
          if (visited.size() >= 2048) {
            return cacheAndReturn(false);
          }
          visited.insert(user);
        }
        if (auto *phi = llvm::dyn_cast<llvm::PHINode>(user)) {
          DerivationState next = recomputePhi(*phi);
          if (next.Derived) {
            setState(phi, next);
          }
          continue;
        }
        if (auto *select = llvm::dyn_cast<llvm::SelectInst>(user)) {
          if (use.getOperandNo() == 0) {
            observations.emplace_back(value, select);
          }
          DerivationState next = recomputeSelect(*select);
          if (next.Derived) {
            setState(select, next);
          }
          continue;
        }
        if (llvm::isa<llvm::StoreInst>(user) ||
            llvm::isa<llvm::LoadInst>(user) ||
            llvm::isa<llvm::ReturnInst>(user) ||
            llvm::isa<llvm::BranchInst>(user) ||
            llvm::isa<llvm::SwitchInst>(user) ||
            llvm::isa<llvm::IndirectBrInst>(user)) {
          observations.emplace_back(value, user);
          continue;
        }
        if (isPureValueInstruction(*user)) {
          DerivationState next = recomputePure(*user);
          if (next.Derived) {
            setState(user, next);
          }
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
          if (std::optional<NativeRegisterBoundaryInfo> boundary =
                  parseNativeRegisterBoundary(*call)) {
            switch (boundary->Kind) {
            case NativeRegisterBoundaryKind::Entry:
            case NativeRegisterBoundaryKind::Exit:
              continue;
            case NativeRegisterBoundaryKind::CallIn:
              observations.emplace_back(value, user);
              continue;
            case NativeRegisterBoundaryKind::CallOut: {
              DerivationState next = recomputePure(*call);
              if (next.Derived) {
                setState(call, next);
              }
              continue;
            }
            }
          }
          llvm::Function *callee = call->getCalledFunction();
          if (callee != nullptr &&
              callee->getName() == "notdec.register.native_frame.keep") {
            continue;
          }
          if (callee != nullptr && callee->isIntrinsic()) {
            if (callee->doesNotAccessMemory()) {
              if (llvm::isInstructionTriviallyDead(call)) {
                // 死 pure intrinsic：不是观察点。
                continue;
              }
              if (call->getType()->isVoidTy()) {
                observations.emplace_back(value, user);
                continue;
              }
              DerivationState next = recomputePure(*call);
              if (next.Derived) {
                setState(call, next);
              }
              continue;
            }
            observations.emplace_back(value, user);
            continue;
          }
          if (callee != nullptr &&
              isNativeX87IntrinsicName(callee->getName())) {
            if (call->getType()->isVoidTy()) {
              observations.emplace_back(value, user);
            } else {
              DerivationState next = recomputePure(*call);
              if (next.Derived) {
                setState(call, next);
              }
            }
            continue;
          }
          if (isAnalyzableCall(*call)) {
            observations.emplace_back(value, user);
            continue;
          }
          // 无法分类的指令保守返回 false（不阻断）。
          return cacheAndReturn(false);
        }
        // 无法分类的指令保守返回 false（不阻断）。
        return cacheAndReturn(false);
      }
    }

    std::set<const llvm::BasicBlock *> barrierBlocks;
    std::set<Edge> barrierEdges;
    for (const auto &[value, user] : observations) {
      auto stateIt = states.find(value);
      if (stateIt == states.end() || !stateIt->second.Derived) {
        continue;
      }
      const DerivationState &state = stateIt->second;
      if (state.Direct) {
        if (user->getParent() != nullptr) {
          barrierBlocks.insert(user->getParent());
        }
      } else if (state.ThroughSelect) {
        // select 单臂条件选择：不产生块障碍，按条件入口读处理。
      } else if (state.ThroughPhi) {
        for (const Edge &edge : state.PendingPhiEdges) {
          barrierEdges.insert(edge);
        }
      }
    }
    if (barrierBlocks.empty() && barrierEdges.empty()) {
      return cacheAndReturn(true);
    }

    // 入口可达性检查：从函数入口做 BFS，只要存在一条绕过所有障碍到达
    // ReturnInst 的路径，就说明该入口值并非无条件必观察，允许阻断。
    llvm::BasicBlock *entryBlock = &function.getEntryBlock();
    llvm::SmallVector<llvm::BasicBlock *, 32> blockWorklist;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> seenBlocks;
    blockWorklist.push_back(entryBlock);
    seenBlocks.insert(entryBlock);
    while (!blockWorklist.empty()) {
      llvm::BasicBlock *block = blockWorklist.pop_back_val();
      if (barrierBlocks.count(block) != 0) {
        continue;
      }
      llvm::Instruction *terminator = block->getTerminator();
      if (llvm::isa<llvm::ReturnInst>(terminator)) {
        return cacheAndReturn(true);
      }
      if (terminator == nullptr) {
        continue;
      }
      for (llvm::BasicBlock *successor : llvm::successors(block)) {
        if (barrierEdges.count(Edge{block, successor}) != 0) {
          continue;
        }
        if (seenBlocks.insert(successor).second) {
          blockWorklist.push_back(successor);
        }
      }
    }
    return cacheAndReturn(false);
  }

  bool processValue(llvm::Value *value, const llvm::APInt &bits) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(value)) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*call);
      if (info) {
        switch (info->Kind) {
        case NativeRegisterBoundaryKind::Entry:
          if (llvm::Function *function = call->getFunction()) {
            if (shouldContainConditionalNonAbiEntry(*function, *call, *info)) {
              // 阻断进入 EntryDemanded（不建形参、不向 caller 传播 call_in），
              // 但仍如实记录 EntryObserved：Phase 3 只对这里请求过的位落
              // 局部寄存器读，不能因 EntryObserved 为零把入口边界折成 0。
              unsigned regWidth = Widths.at(info->Global);
              llvm::APInt wanted =
                  bits.zextOrTrunc(regWidth).shl(info->BitOffset);
              llvm::APInt &observed = EntryObserved[function][info->Global];
              if (observed.getBitWidth() != regWidth) {
                observed = llvm::APInt(regWidth, 0);
              }
              observed |= wanted;
              return true;
            }
            unsigned regWidth = Widths.at(info->Global);
            addEntryDemanded(
                function, info->Global,
                bits.zextOrTrunc(regWidth).shl(info->BitOffset),
                /*closedReturnEntry=*/false,
                /*explicitInterfaceUse=*/false,
                /*incomingHard=*/CurrentPropagationHard);
          }
          return true;
        case NativeRegisterBoundaryKind::CallIn:
          enqueue(info->Value, bits);
          return true;
        case NativeRegisterBoundaryKind::CallOut:
          processCallOut(call, *info, bits);
          return true;
        case NativeRegisterBoundaryKind::Exit:
          enqueue(info->Value, bits);
          return true;
        }
      }
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call)) {
        enqueue(partial->Value, bits);
        return true;
      }
      if (parseNativeRegisterPartialRead(*call)) {
        return true;
      }
      if (!isAnalyzableCall(*call)) {
        // notdec.register.* / notdec.unknown.* 等辅助标记（边界与 partial
        // 已在上方处理）：其参数不是寄存器需求，绝不入队。产生值的 LLVM
        // intrinsic（llvm.fshl/llvm.ctlz/llvm.bswap 等纯值计算）与产生值
        // 的 x87 intrinsic 虽不是 ABI 调用点，结果被观察时其操作数同样被
        // 观察，必须按满宽传播被观察位，否则入口值会被误判零需求并使整
        // 函数折叠（如 raw_hasher 的 llvm.fshl.i64）。
        llvm::Function *callee = call->getCalledFunction();
        bool producesValue = !call->getType()->isVoidTy();
        bool isValueIntrinsic =
            callee != nullptr &&
            (callee->isIntrinsic() ||
             isNativeX87IntrinsicName(callee->getName()));
        if (producesValue && isValueIntrinsic) {
          for (llvm::Value *arg : call->args()) {
            if (llvm::isa<llvm::MetadataAsValue>(arg)) {
              continue;
            }
            enqueueAtUser(*call, arg, fullMaskFor(arg));
          }
        }
        return true;
      }
      for (llvm::Value *arg : call->args()) {
        enqueue(arg, fullMaskFor(arg));
      }
      return true;
    }
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr) {
      return false;
    }
    transferInstruction(*inst, bits);
    return true;
  }

  void transferInstruction(llvm::Instruction &inst, const llvm::APInt &bits) {
    auto enqueueOperand = [&](unsigned index, const llvm::APInt &operandBits) {
      if (index < inst.getNumOperands()) {
        enqueueAtUser(inst, inst.getOperand(index), operandBits);
      }
    };
    switch (inst.getOpcode()) {
    case llvm::Instruction::Trunc:
    case llvm::Instruction::BitCast:
    case llvm::Instruction::Freeze:
      enqueueOperand(0, bits);
      return;
    case llvm::Instruction::ZExt:
      enqueueOperand(0, bits);
      return;
    case llvm::Instruction::SExt: {
      unsigned srcWidth = valueBitWidth(inst.getOperand(0));
      llvm::APInt sourceBits = bits.zextOrTrunc(srcWidth);
      llvm::APInt high = bits & ~llvm::APInt::getLowBitsSet(
                                    bits.getBitWidth(), srcWidth);
      if (!high.isZero() && srcWidth != 0) {
        sourceBits |= llvm::APInt::getSignMask(srcWidth);
      }
      enqueueOperand(0, sourceBits);
      return;
    }
    case llvm::Instruction::PHI: {
      auto *phiNode = llvm::cast<llvm::PHINode>(&inst);
      for (unsigned i = 0; i < phiNode->getNumIncomingValues(); ++i) {
        enqueueAtPhiEdge(phiNode, i, bits);
      }
      return;
    }
    case llvm::Instruction::Select:
      // 条件本身被观察（决定选哪个值），按 1 位、再走 icmp 的传播。
      enqueueOperand(0, llvm::APInt::getAllOnes(1));
      enqueueOperand(1, bits);
      enqueueOperand(2, bits);
      return;
    case llvm::Instruction::ICmp:
    case llvm::Instruction::FCmp:
      enqueueOperand(0, fullMaskFor(inst.getOperand(0)));
      enqueueOperand(1, fullMaskFor(inst.getOperand(1)));
      return;
    case llvm::Instruction::And:
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(inst.getOperand(0))) {
        enqueueOperand(1, bits & constant->getValue());
      } else if (auto *constant =
                     llvm::dyn_cast<llvm::ConstantInt>(inst.getOperand(1))) {
        enqueueOperand(0, bits & constant->getValue());
      } else {
        enqueueOperand(0, bits);
        enqueueOperand(1, bits);
      }
      return;
    case llvm::Instruction::Or:
    case llvm::Instruction::Xor:
      if (inst.getOpcode() == llvm::Instruction::Xor &&
          inst.getOperand(0) == inst.getOperand(1)) {
        return;
      }
      enqueueOperand(0, bits);
      enqueueOperand(1, bits);
      return;
    case llvm::Instruction::LShr:
      if (auto *shift =
              llvm::dyn_cast<llvm::ConstantInt>(inst.getOperand(1))) {
        unsigned amount = static_cast<unsigned>(shift->getLimitedValue());
        unsigned srcWidth = valueBitWidth(inst.getOperand(0));
        if (amount < srcWidth) {
          enqueueOperand(0, bits.shl(amount).zextOrTrunc(srcWidth));
        }
        return;
      }
      enqueueOperand(0, fullMaskFor(inst.getOperand(0)));
      enqueueOperand(1, fullMaskFor(inst.getOperand(1)));
      return;
    case llvm::Instruction::Shl:
      if (auto *shift =
              llvm::dyn_cast<llvm::ConstantInt>(inst.getOperand(1))) {
        unsigned amount = static_cast<unsigned>(shift->getLimitedValue());
        if (amount < bits.getBitWidth()) {
          enqueueOperand(0, bits.lshr(amount));
        }
        return;
      }
      enqueueOperand(0, fullMaskFor(inst.getOperand(0)));
      enqueueOperand(1, fullMaskFor(inst.getOperand(1)));
      return;
    case llvm::Instruction::AShr:
      enqueueOperand(0, fullMaskFor(inst.getOperand(0)));
      return;
    case llvm::Instruction::UDiv:
    case llvm::Instruction::SDiv:
    case llvm::Instruction::URem:
    case llvm::Instruction::SRem:
      enqueueOperand(0, fullMaskFor(inst.getOperand(0)));
      enqueueOperand(1, fullMaskFor(inst.getOperand(1)));
      return;
    case llvm::Instruction::Load: {
      auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
          inst.getOperand(0)->stripPointerCasts());
      if (global != nullptr && Units.count(global) != 0) {
        return;
      }
      if (observeFrameLoad(llvm::cast<llvm::LoadInst>(inst), bits)) {
        return;
      }
      initializeAddressChain(inst.getOperand(0));
      return;
    }
    case llvm::Instruction::GetElementPtr:
    case llvm::Instruction::IntToPtr:
    case llvm::Instruction::PtrToInt:
    case llvm::Instruction::AddrSpaceCast:
      initializeAddressChain(&inst);
      return;
    case llvm::Instruction::InsertValue:
    case llvm::Instruction::ExtractValue:
    case llvm::Instruction::InsertElement:
    case llvm::Instruction::ExtractElement:
    case llvm::Instruction::ShuffleVector:
      for (llvm::Value *operand : inst.operand_values()) {
        enqueue(operand, fullMaskFor(operand));
      }
      return;
    case llvm::Instruction::Add:
    case llvm::Instruction::Sub: {
      // 低位进位会一路影响最高被观察位：即使只观察结果的 bit 12..63
      // （例如 `(x + 4095) & -4096`），bit 0..11 的进位也决定这些高位。
      // 因此 Add/Sub 的任一操作数都要从 bit 0 连续观察到结果最高位。
      if (bits.isZero()) {
        return;
      }
      llvm::APInt operandBits = llvm::APInt::getLowBitsSet(
          bits.getBitWidth(), bits.getActiveBits());
      enqueueOperand(0, operandBits);
      enqueueOperand(1, operandBits);
      return;
    }
    case llvm::Instruction::Mul: {
      // 常量乘数的尾随零位会让结果低 tz 位恒为零：只观察结果的 bit
      // [0, active) 时，该操作数只需从 bit 0 观察到 active - tz
      // （例如 `(x >> 8) * -256` 只观察 x 的 bit 8..31）。
      if (bits.isZero()) {
        return;
      }
      unsigned width = bits.getBitWidth();
      unsigned active = bits.getActiveBits();
      for (unsigned index = 0; index < 2; ++index) {
        auto *otherConst = llvm::dyn_cast<llvm::ConstantInt>(
            inst.getOperand(1 - index));
        if (otherConst != nullptr) {
          if (otherConst->isZero()) {
            continue;
          }
          unsigned trailingZeros = otherConst->getValue().countr_zero();
          if (active > trailingZeros) {
            enqueueOperand(index,
                           llvm::APInt::getLowBitsSet(
                               width, active - trailingZeros));
          }
          continue;
        }
        enqueueOperand(index, llvm::APInt::getLowBitsSet(width, active));
      }
      return;
    }
    default:
      // 没有逐位映射的指令：操作数按满宽保守地进入被观察位。
      for (llvm::Value *operand : inst.operand_values()) {
        enqueueAtUser(inst, operand, fullMaskFor(operand));
      }
      return;
    }
  }

  void buildShapes(NativeRegisterDemandSummary &summary) {
    // IR 在分析期只读：构造时已解析的 Phase 1 事实直接原地合成为 demand
    // shape 事实，避免再次读取/解析 Module metadata 与整表拷贝。
    synthesizeDemandFactsInPlace(Facts, Module, summary, Units);
    std::map<llvm::Function *, SignatureShape> shapes =
        buildDemandSignatureShapesFromFacts(Module, Facts, Units, Abi,
                                            /*abiForAllFunctions=*/false);
    for (auto &[function, shape] : shapes) {
      NativeRegisterDemandShapeFacts out;
      AbiConvention own = abiConventionFor(*function, false);
      out.FunctionName =
          (own == AbiConvention::Internal ? "" : "ext:") +
          function->getName().str();
      out.VarArg = shape.VarArg;
      for (const NativeSignatureSlot &slot : shape.Params) {
        ++out.Params;
        if (slot.Unit != nullptr) {
          out.ParamWidths[slot.Unit->Name] +=
              static_cast<int64_t>(slot.SizeBits);
        }
      }
      for (const NativeSignatureSlot &slot : shape.Returns) {
        ++out.Returns;
        if (slot.Unit != nullptr) {
          out.ReturnWidths[slot.Unit->Name] +=
              static_cast<int64_t>(slot.SizeBits);
        }
      }
      summary.Shapes.push_back(std::move(out));
    }
  }

  NativeRegisterDemandSummary buildSummary() {
    NativeRegisterDemandSummary summary;
    for (auto &[global, unit] : Units) {
      (void)global;
      (void)unit;
    }
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      NativeRegisterDemandFunctionFacts out;
      out.FunctionName = function.getName().str();
      auto factsIt = Facts.find(&function);
      out.NoReturn = factsIt != Facts.end() && factsIt->second.NoReturn;
      for (const RegisterUnit *unitPtr : unitsInCreationOrder(Module, Units)) {
        const RegisterUnit &unit = *unitPtr;
        if (Ignored.count(unit.Name) != 0 || isSegmentBaseUnit(unit.Name)) {
          continue;
        }
        unsigned width = Widths[unit.Global];
        if (width == 0) {
          continue;
        }
        NativeRegisterDemandRegisterFacts reg;
        reg.Name = unit.Name;
        reg.MayBeDefined = llvm::APInt(width, 0);
        reg.MayBeEntry = llvm::APInt::getAllOnes(width);
        reg.MayUseEntry = llvm::APInt(width, 0);
        if (factsIt != Facts.end()) {
          auto factIt = factsIt->second.Registers.find(unit.Name);
          if (factIt != factsIt->second.Registers.end()) {
            reg.MayBeDefined = normalize(factIt->second.MayBeDefinedMask, width);
            reg.MayBeEntry = normalize(factIt->second.MayBeEntryMask, width);
            reg.MayUseEntry = normalize(factIt->second.MayUseEntryMask, width);
          }
        }
        reg.EntryDemanded = normalize(entryMask(&function, unit.Global), width);
        reg.EntryObserved =
            normalize(observedMask(&function, unit.Global), width);
        reg.LiveOut = normalize(liveMask(&function, unit.Global), width);
        reg.ReturnEntry = reg.EntryDemanded & reg.MayBeEntry & reg.MayBeDefined;
        reg.BoundaryRead = normalize(boundaryMask(&function, unit.Global), width);
        reg.ExternalReturn = normalize(externalMask(&function, unit.Global), width);
        summary.ExternalBoundaryReadBits +=
            static_cast<uint64_t>(reg.BoundaryRead.popcount());
        out.Registers.emplace(unit.Name, std::move(reg));
      }
      summary.Functions.push_back(std::move(out));
    }
    for (auto &[call, facts] : CallsiteFacts) {
      NativeRegisterDemandCallsiteFacts out;
      out.Call = call;
      out.CalleeName =
          call->getCalledFunction() != nullptr
              ? call->getCalledFunction()->getName().str()
              : std::string("<indirect>");
      out.ExternalReturn = std::move(facts.ExternalReturn);
      out.MissingEntry = std::move(facts.MissingEntry);
      summary.Callsites.push_back(std::move(out));
    }
    buildShapes(summary);
    summary.DemandedValues = DemandedValuesSeen;
    summary.CallOutEdges = CallOutEdgeCount;
    summary.MissingEntryChannelBits = MissingEntryChannelBits;
    summary.IrUnchanged = beforeInstructionCount == afterInstructionCount &&
                          beforeMetadataCount == afterMetadataCount;
    summary.CallOutObserved = std::move(CallOutObserved);
    return summary;
  }

  std::string unitNameForGlobal(llvm::GlobalVariable *global) const {
    for (auto &[candidate, unit] : Units) {
      if (candidate == global) {
        return unit.Name;
      }
    }
    return {};
  }

  llvm::APInt observedMask(llvm::Function *function,
                           llvm::GlobalVariable *global) const {
    auto fnIt = EntryObserved.find(function);
    if (fnIt == EntryObserved.end()) {
      return llvm::APInt();
    }
    auto regIt = fnIt->second.find(global);
    return regIt == fnIt->second.end() ? llvm::APInt() : regIt->second;
  }

  llvm::APInt entryMask(llvm::Function *function,
                        llvm::GlobalVariable *global) const {
    auto fnIt = EntryDemanded.find(function);
    if (fnIt == EntryDemanded.end()) {
      return llvm::APInt();
    }
    auto it = fnIt->second.find(global);
    return it == fnIt->second.end() ? llvm::APInt() : it->second;
  }

  llvm::APInt liveMask(llvm::Function *function,
                       llvm::GlobalVariable *global) const {
    auto fnIt = LiveOut.find(function);
    if (fnIt == LiveOut.end()) {
      return llvm::APInt();
    }
    auto it = fnIt->second.find(global);
    return it == fnIt->second.end() ? llvm::APInt() : it->second;
  }

  llvm::APInt boundaryMask(llvm::Function *function,
                           llvm::GlobalVariable *global) const {
    auto fnIt = BoundaryRead.find(function);
    if (fnIt == BoundaryRead.end()) {
      return llvm::APInt();
    }
    auto it = fnIt->second.find(global);
    return it == fnIt->second.end() ? llvm::APInt() : it->second;
  }

  llvm::APInt externalMask(llvm::Function *function,
                           llvm::GlobalVariable *global) const {
    auto fnIt = ExternalReturn.find(function);
    if (fnIt == ExternalReturn.end()) {
      return llvm::APInt();
    }
    auto it = fnIt->second.find(global);
    return it == fnIt->second.end() ? llvm::APInt() : it->second;
  }

  llvm::Module &Module;
  NativeRegisterDemandOptions Options;
  bool Win64Abi = false;
  llvm::GlobalVariable *StackPointer = nullptr;
  NativeExternalPrototypeMap OwnedPrototypes;
  const NativeExternalPrototypeMap *Prototypes = nullptr;
  // Phase 1 交接的外部声明输入形状 / 间接调用逐点输入槽。
  NativeExternalCallShapeMap InferredExternalShapes;
  std::map<const llvm::CallBase *,
           std::vector<NativeRegisterCallInputSlot>>
      IndirectCallInputs;
  std::map<const llvm::CallBase *, IndirectCallReturnHint>
      IndirectCallReturnHints;
  // 内部 vararg 尾巴里暂时不能确认是否为固定形参的 call_in：等该函数该寄存器
  // 的 EntryDemanded 满足固定形参覆盖条件（bit 0，或经
  // entrySlotAllowsSparseHighBitParam 允许的稀疏高位）再唤醒。
  std::map<llvm::Function *,
           std::map<llvm::GlobalVariable *, std::vector<llvm::Value *>>>
      DeferredInternalVarArgCallIns;
  std::map<llvm::Function *,
           std::unique_ptr<NativeStackAddressAnalysis>>
      StackAnalyses;
  std::set<llvm::AllocaInst *> NonEscapingFrames;
  std::map<llvm::AllocaInst *, int64_t> SafeLowFrameBounds;
  std::map<llvm::AllocaInst *, std::vector<FrameStore>> FrameStores;
  std::map<llvm::AllocaInst *,
           std::map<llvm::BasicBlock *, std::vector<FrameStore>>>
      FrameStoresByBlock;
  std::map<llvm::Function *, std::vector<llvm::AllocaInst *>> FrameBases;
  // 分析期 IR 只读：帧访问索引（ptrtoint 使用点已按 kMaxDepth/kMaxNodes
  // 预算预解析，load 含未解析偏移保守标记）、按块编号的 CFG 双向可达性
  // 位图以及 callee-saved 证明结果都可安全复用。
  std::map<llvm::AllocaInst *, FrameAccessIndex> FrameAccessIndexes;
  std::set<llvm::Function *> FrameAccessIndexedFunctions;
  std::map<llvm::Function *, FunctionBlockReachability> BlockReachabilities;
  llvm::DenseSet<const llvm::StoreInst *> NonEscapingFrameStores;
  llvm::DenseMap<llvm::StoreInst *, bool> ProvenCalleeSavedFrameStoreCache;
  llvm::DenseMap<PreservedCalleeSavedGlobalCacheKey, llvm::GlobalVariable *,
                 PreservedCalleeSavedGlobalCacheKeyInfo>
      ProvenPreservedCalleeSavedGlobalCache;
  std::map<llvm::Function *, std::vector<NativeSignatureSlot>>
      CalleeStackParams;
  std::map<llvm::GlobalVariable *, RegisterUnit> Units;
  AbiFacts Abi;
  std::map<llvm::Function *, FunctionSummaryFacts> Facts;
  std::set<std::string> Ignored;
  std::map<llvm::GlobalVariable *, unsigned> Widths;
  std::map<llvm::Function *, std::vector<llvm::CallInst *>> ExitNodes;
  std::map<std::pair<llvm::Function *, uint64_t>,
           std::vector<llvm::CallBase *>>
      CallsiteById;
  std::map<llvm::Function *, std::unique_ptr<llvm::DominatorTree>> Dominators;
  std::map<llvm::CallBase *, std::map<RegisterRangeKey, llvm::CallInst *>>
      CallIns;
  std::map<llvm::CallBase *, std::map<RegisterRangeKey, llvm::CallInst *>>
      CallOuts;
  // 动态 SP 调用点归属：owner 调用 -> 其 callsite_sp 锚点（index 按
  // callsiteId 建立，与 CallIns 的归属规则一致）。
  llvm::DenseMap<llvm::CallBase *, llvm::CallInst *> CallsiteSpByOwner;
  std::map<llvm::Function *, std::vector<llvm::CallBase *>> Callers;
  llvm::DenseMap<llvm::Value *, llvm::APInt> Demand;
  llvm::DenseMap<llvm::Value *, llvm::APInt> HardDemand;
  bool CurrentPropagationHard = true;
  std::deque<llvm::Value *> Worklist;
  llvm::DenseSet<llvm::Value *> InWorklist;
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      LiveOut;
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      HardLiveOut;
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      EntryDemanded;
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      HardEntryDemanded;
  // addEntryDemanded 在 MayUseEntry 过滤之前请求过的位。
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      EntryObserved;
  // unaffectedParamReachesUnclosableExternal 的静态结果缓存（Callers/
  // CallIns 在一次分析内不变）。
  std::map<std::pair<llvm::Function *, llvm::GlobalVariable *>, bool>
      UnaffectedExternalCache;
  // exitRegisterHasOnlyNonAbiClobberOrEntrySources 的顶层结果缓存
  // （ExitNodes/Facts 在一次分析内不变；仅顶层无环上下文的结果可入缓存）。
  std::map<std::pair<const llvm::Function *, const llvm::GlobalVariable *>,
           bool>
      NonAbiClobberExitCache;
  // exitFloatRegisterHasOnlyNonFloatClobberOrEntrySources 的顶层结果缓存。
  std::map<std::pair<const llvm::Function *, const llvm::GlobalVariable *>,
           bool>
      ExitFloatOnlyNonFloatClobberCache;
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      BoundaryRead;
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      ExternalReturn;
  std::map<llvm::CallBase *, NativeRegisterDemandCallsiteFacts> CallsiteFacts;
  std::map<const llvm::CallInst *, llvm::APInt> CallOutObserved;
  // shouldContainConditionalNonAbiEntry 的 per-entry-node 结果缓存（IR 在
  // 分析期只读，同一次分析内结果不变）。
  llvm::DenseMap<const llvm::CallInst *, bool> ConditionalNonAbiEntryCache;
  uint64_t DemandedValuesSeen = 0;
  uint64_t CallOutEdgeCount = 0;
  uint64_t MissingEntryChannelBits = 0;
  uint64_t beforeInstructionCount = 0;
  uint64_t beforeMetadataCount = 0;
  uint64_t afterInstructionCount = 0;
  uint64_t afterMetadataCount = 0;
};

NativeRegisterDemandSummary
runNativeRegisterDemandAnalysis(llvm::Module &module,
                                const NativeRegisterDemandOptions &options) {
  DemandAnalyzer analyzer(module, options);
  NativeRegisterDemandSummary summary = analyzer.run();
  if (options.PrintSummary) {
    printNativeRegisterDemandSummary(summary, llvm::errs());
  }
  return summary;
}

void printNativeRegisterDemandSummary(
    const NativeRegisterDemandSummary &summary, llvm::raw_ostream &os) {
  os << "Native register demand: functions=" << summary.Functions.size()
     << " demanded_values=" << summary.DemandedValues
     << " call_out_edges=" << summary.CallOutEdges
     << " external_boundary_read_bits=" << summary.ExternalBoundaryReadBits
     << " missing_entry_channel_bits=" << summary.MissingEntryChannelBits
     << " ir_unchanged=" << (summary.IrUnchanged ? "true" : "false") << "\n";
  uint64_t params = 0;
  uint64_t returns = 0;
  uint64_t varargs = 0;
  uint64_t internalShapes = 0;
  for (const auto &shape : summary.Shapes) {
    ++internalShapes;
    params += shape.Params;
    returns += shape.Returns;
    varargs += shape.VarArg ? 1 : 0;
  }
  os << "Native register demand shapes: internal_functions=" << internalShapes
     << " params=" << params << " returns=" << returns
     << " varargs=" << varargs << "\n";
  const char *dumpName = ::getenv("NOTDEC_DEMAND_DUMP");
  if (dumpName != nullptr) {
    for (const auto &function : summary.Functions) {
      if (function.FunctionName != dumpName) {
        continue;
      }
      os << "demand dump fn=" << function.FunctionName << "\n";
      for (const auto &[name, reg] : function.Registers) {
        auto hex = [](const llvm::APInt &mask) {
          if (mask.getBitWidth() == 0 || mask.isZero()) {
            return std::string("0");
          }
          llvm::SmallVector<char, 32> text;
          mask.toStringUnsigned(text, 16);
          return std::string(text.begin(), text.end());
        };
        os << "  " << name << " def=0x" << hex(reg.MayBeDefined)
           << " entry=0x" << hex(reg.MayBeEntry) << " use=0x"
           << hex(reg.MayUseEntry) << " demanded=0x" << hex(reg.EntryDemanded)
           << " liveout=0x" << hex(reg.LiveOut) << " returnEntry=0x"
           << hex(reg.ReturnEntry) << " boundary=0x" << hex(reg.BoundaryRead)
           << " ext=0x" << hex(reg.ExternalReturn) << "\n";
      }
    }
  }
  for (const auto &shape : summary.Shapes) {
    os << "  shape " << shape.FunctionName << " params=" << shape.Params
       << " returns=" << shape.Returns;
    if (!shape.ParamWidths.empty()) {
      os << " p:[";
      for (const auto &[name, bits] : shape.ParamWidths) {
        os << name << "=" << bits << " ";
      }
      os << "]";
    }
    if (!shape.ReturnWidths.empty()) {
      os << " r:[";
      for (const auto &[name, bits] : shape.ReturnWidths) {
        os << name << "=" << bits << " ";
      }
      os << "]";
    }
    os << "\n";
  }
}


void synthesizeDemandFactsInPlace(
    std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    llvm::Module &module, const NativeRegisterDemandSummary &demand,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  std::map<std::string, const NativeRegisterDemandFunctionFacts *> byName;
  for (const auto &function : demand.Functions) {
    byName.emplace(function.FunctionName, &function);
  }
  auto widthOf = [&](llvm::GlobalVariable *global) {
    for (auto &[candidate, unit] : units) {
      if (candidate != global) {
        continue;
      }
      auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
      return type == nullptr ? 0u : type->getBitWidth();
    }
    return 0u;
  };
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    FunctionSummaryFacts &fn = facts[&function];
    auto demandIt = byName.find(function.getName().str());
    for (auto &[global, unit] : units) {
      unsigned width = widthOf(global);
      if (width == 0) {
        continue;
      }
      SummaryRegisterFact &reg = fn.Registers[unit.Name];
      if (reg.MayBeDefinedMask.getBitWidth() == 0) {
        reg.MayBeDefinedMask = llvm::APInt(width, 0);
        reg.MayBeEntryMask = llvm::APInt::getAllOnes(width);
        reg.MayUseEntryMask = llvm::APInt(width, 0);
      }
      const NativeRegisterDemandRegisterFacts *demandReg = nullptr;
      if (demandIt != byName.end()) {
        auto regIt = demandIt->second->Registers.find(unit.Name);
        if (regIt != demandIt->second->Registers.end()) {
          demandReg = &regIt->second;
        }
      }
      llvm::APInt entry = llvm::APInt(width, 0);
      llvm::APInt live = llvm::APInt(width, 0);
      if (demandReg != nullptr) {
        entry = normalize(demandReg->EntryDemanded, width);
        live = normalize(demandReg->LiveOut, width);
      }
      llvm::APInt defined = normalize(reg.MayBeDefinedMask, width);
      llvm::APInt mayEntry = normalize(reg.MayBeEntryMask, width);
      // 保留 Phase 1 的原始结构效应入口读集合，供接口重建区分"真正的入口
      // 参数"与"低位已被局部写覆盖的中段读"。这里不能拿已经裁剪的位级
      // EntryDemanded 当这个判据：`and %rdi, 0x600` 的 EntryDemanded 只有
      // bits 9..10，但原始 MayUseEntry 明确从 bit 0 开始。
      llvm::APInt rawUseEntry = normalize(
          reg.RawMayUseEntryMask.getBitWidth() != 0
              ? reg.RawMayUseEntryMask
              : reg.MayUseEntryMask,
          width);
      if (rawUseEntry.getBitWidth() == 0) {
        // 结构效应明确"没有入口读"时也留下一个零值（位宽完整）的原始集合，
        // 让接口重建知道这是 Phase 2 的完整事实（返回槽仍可能从 MayBeDefined
        // 从 bit 0 起闭合成形），而不是旧路径缺少原始字段。
        rawUseEntry = llvm::APInt(width, 0);
      }
      // 显式跨寄存器 Entry 变参尾参 / 闭合 ReturnEntry 以 bit 0 起点包络后
      // 可能覆盖 Phase 1 结构效应未记到的位；这些位已经由 Phase 2 的显式
      // 接口使用闭合，起点判据必须接受它们，不能再按原始中段读裁掉形参。
      rawUseEntry |= entry;
      reg.RawMayUseEntryMask = rawUseEntry;
      reg.MayUseEntryMask = entry;
      reg.MayUseEntry = !entry.isZero();
      reg.LiveOutMask = live;
      reg.LiveOut = !live.isZero();
      // 只把真正已被入口形参闭合承载的 ReturnEntry 位交给签名侧：用
      // EntryDemanded（已按原始入口读 + 调用点 call_in 覆盖闭合）与
      // MayBeEntry/MayBeDefined 求交，不能再用 LiveOut，否则
      // RegisterSignatureSlots 会把未闭合的 live 位重新并进 paramMask。
      reg.ReturnEntryMask = entry & mayEntry & defined;
    }
  }
}

std::map<llvm::Function *, FunctionSummaryFacts>
synthesizeDemandFacts(
    llvm::Module &module, const NativeRegisterDemandSummary &demand,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi) {
  (void)abi;
  std::map<llvm::Function *, FunctionSummaryFacts> facts =
      readRegisterSummaryFacts(module);
  synthesizeDemandFactsInPlace(facts, module, demand, units);
  return facts;
}

std::map<llvm::Function *, SignatureShape>
buildDemandSignatureShapesFromFacts(
    llvm::Module &module,
    const std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, bool abiForAllFunctions) {
  std::map<llvm::Function *, SignatureShape> shapes;
  for (llvm::Function &function : module) {
    if (function.isDeclaration() || function.isIntrinsic() ||
        function.getName().starts_with("notdec.")) {
      continue;
    }
    AbiConvention own = abiConventionFor(function, abiForAllFunctions);
    shapes[&function] =
        shapeForInternalFunction(function, units, facts, abi, own, false);
  }
  return shapes;
}

std::map<llvm::Function *, SignatureShape>
buildDemandSignatureShapes(
    llvm::Module &module, const NativeRegisterDemandSummary &demand,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, bool abiForAllFunctions) {
  std::map<llvm::Function *, FunctionSummaryFacts> facts =
      synthesizeDemandFacts(module, demand, units, abi);
  return buildDemandSignatureShapesFromFacts(module, facts, units, abi,
                                             abiForAllFunctions);
}

} // namespace notdec::bin2llvm
