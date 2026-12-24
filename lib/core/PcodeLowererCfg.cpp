#include "PcodeToLLVMInternal.h"

namespace notdec::bin2llvm {

std::string PcodeLowerer::addressFunctionName(uint64_t address) {
    std::ostringstream os;
    os << "notdec_native_" << std::hex << address;
    return os.str();
  }

std::optional<uint64_t> PcodeLowerer::directTarget(const PcodeOpView &op,
                                       size_t inputIndex) {
    if (op.Inputs.size() <= inputIndex ||
        op.Inputs[inputIndex].Space != "ram") {
      return std::nullopt;
    }
    return op.Inputs[inputIndex].Offset;
  }

std::optional<size_t> PcodeLowerer::relativeTargetIndex(size_t opIndex,
                                            const PcodeOpView &op,
                                            size_t inputIndex,
                                            size_t opCount) {
    if (op.Inputs.size() <= inputIndex ||
        op.Inputs[inputIndex].Space != "const") {
      return std::nullopt;
    }

    int64_t offset = relativeBranchOffset(op.Inputs[inputIndex]);
    if (offset < 0) {
      uint64_t magnitude = static_cast<uint64_t>(-(offset + 1)) + 1;
      if (opIndex < magnitude) {
        return std::nullopt;
      }
    }
    if (offset > 0 &&
        static_cast<uint64_t>(offset) > opCount - opIndex) {
      return std::nullopt;
    }
    size_t target =
        static_cast<size_t>(static_cast<int64_t>(opIndex) + offset);
    if (target >= opCount) {
      return std::nullopt;
    }
    return target;
  }

int64_t PcodeLowerer::relativeBranchOffset(const VarnodeView &target) {
    uint32_t bits = bitWidth(target.Size);
    if (bits >= 64) {
      return static_cast<int64_t>(target.Offset);
    }
    uint64_t signBit = uint64_t{1} << (bits - 1);
    uint64_t mask = (uint64_t{1} << bits) - 1;
    uint64_t value = target.Offset & mask;
    if ((value & signBit) == 0) {
      return static_cast<int64_t>(value);
    }
    return -static_cast<int64_t>((~value & mask) + 1);
  }

void PcodeLowerer::addBlockStart(std::set<size_t> &starts,
                     const std::map<uint64_t, size_t> &firstOpForAddress,
                     uint64_t address) {
    auto it = firstOpForAddress.find(address);
    if (it != firstOpForAddress.end()) {
      starts.insert(it->second);
    }
  }

void PcodeLowerer::addNativeBlockStart(std::set<size_t> &starts, size_t start,
                           uint64_t blockAddress, uint64_t blockEnd,
                           bool internalPcodeBlock ) {
    // A p-code branch can target the start of its own machine block, for
    // example a tight loop ending in `jae block_start`.  That is still a real
    // native block, not an instruction-internal p-code split.  Keep the first
    // native mapping so conditional lowering will consult native CFG facts for
    // the false edge.
    if (internalPcodeBlock && starts.count(start) != 0 &&
        NativeInternalPcodeStarts.count(start) == 0) {
      return;
    }
    starts.insert(start);
    NativeBlockAddressForStart[start] =
        internalPcodeBlock ? (*CurrentProgramOps)[start].Address : blockAddress;
    NativeParentBlockAddressForStart[start] = blockAddress;
    NativeBlockEndForStart[start] = blockEnd;
    if (internalPcodeBlock) {
      NativeInternalPcodeStarts.insert(start);
    }
  }

bool PcodeLowerer::buildBasicBlocks(const PcodeProgram &program,
                        std::string &errorMessage) {
    std::map<uint64_t, size_t> firstOpForAddress;
    for (size_t index = 0; index < program.Ops.size(); ++index) {
      firstOpForAddress.try_emplace(program.Ops[index].Address, index);
    }

    std::set<size_t> starts;
    // 排序一次：覆盖率检查会对每个 p-code op 遍历一遍 block ranges，
    // 之前每次遍历都重新构造并排序 vector（main 这类函数上是 O(ops*blocks log blocks)）。
    const std::vector<std::pair<uint64_t, uint64_t>> nativeRanges =
        usesNativeCfg() ? sortedNativeRanges()
                        : std::vector<std::pair<uint64_t, uint64_t>>();
    if (usesNativeCfg()) {
      for (const auto &[blockAddress, blockEnd] : nativeRanges) {
        if (blockEnd <= blockAddress) {
          std::ostringstream os;
          os << "native block 0x" << std::hex << blockAddress
             << " has an invalid block range ending at 0x" << blockEnd;
          errorMessage = os.str();
          return false;
        }
        bool foundPcodeInBlock = false;
        for (size_t index = 0; index < program.Ops.size(); ++index) {
          uint64_t opAddress = program.Ops[index].Address;
          if (opAddress >= blockAddress && opAddress < blockEnd) {
            addNativeBlockStart(starts, index, blockAddress, blockEnd);
            foundPcodeInBlock = true;
            break;
          }
        }
        if (!foundPcodeInBlock) {
          EmptyNativeBlockAddresses.push_back(blockAddress);
        }
      }
      if (starts.empty() && EmptyNativeBlockAddresses.empty()) {
        errorMessage = "native block ranges do not cover any p-code op";
        return false;
      }
      for (size_t index = 0; index < program.Ops.size(); ++index) {
        // x87 window instructions are lowered as a unit (their internal
        // CBRANCH edges, e.g. FCMOVcc, are group-private), so terminators
        // inside a window group must not split the native block.
        if (auto x87It = X87Groups.find(index);
            x87It != X87Groups.end()) {
          index = x87It->second.End - 1;
          continue;
        }
        const PcodeOpView &op = program.Ops[index];
        if (!isTerminator(op.Opcode)) {
          continue;
        }
        auto range = nativeRangeForAddress(op.Address);
        if (!range) {
          continue;
        }
        auto [blockAddress, blockEnd] = *range;
        if (index + 1 < program.Ops.size() &&
            program.Ops[index + 1].Address >= blockAddress &&
            program.Ops[index + 1].Address < blockEnd) {
          addNativeBlockStart(starts, index + 1, blockAddress, blockEnd,
                              /*internalPcodeBlock=*/true);
        }
        if (op.Opcode == PcodeOpcode::Branch ||
            op.Opcode == PcodeOpcode::CBranch) {
          if (auto target = directTarget(op, 0)) {
            auto targetIt = firstOpForAddress.find(*target);
            if (targetIt != firstOpForAddress.end() &&
                *target >= blockAddress && *target < blockEnd) {
              addNativeBlockStart(starts, targetIt->second, blockAddress,
                                  blockEnd,
                                  /*internalPcodeBlock=*/true);
            }
          } else if (auto targetIndex = relativeTargetIndex(
                         index, op, 0, program.Ops.size())) {
            uint64_t targetAddress = program.Ops[*targetIndex].Address;
            if (targetAddress >= blockAddress && targetAddress < blockEnd) {
              addNativeBlockStart(starts, *targetIndex, blockAddress, blockEnd,
                                  /*internalPcodeBlock=*/true);
            }
          }
        }
      }
    }
    if (!usesNativeCfg()) {
      starts.insert(0);
      for (size_t index = 0; index < program.Ops.size(); ++index) {
        if (auto x87It = X87Groups.find(index);
            x87It != X87Groups.end()) {
          index = x87It->second.End - 1;
          continue;
        }
        const PcodeOpView &op = program.Ops[index];
        if (op.Opcode == PcodeOpcode::Branch ||
            op.Opcode == PcodeOpcode::BranchInd ||
            op.Opcode == PcodeOpcode::CBranch) {
          if (auto target = directTarget(op, 0)) {
            addBlockStart(starts, firstOpForAddress, *target);
          } else if (auto targetIndex = relativeTargetIndex(
                         index, op, 0, program.Ops.size())) {
            starts.insert(*targetIndex);
          }
        }

        if (isTerminator(op.Opcode) && index + 1 < program.Ops.size()) {
          starts.insert(index + 1);
        }
      }
    }
    if (usesNativeCfg()) {
      for (const PcodeOpView &op : program.Ops) {
        bool covered = false;
        for (const auto &[blockAddress, blockEnd] : nativeRanges) {
          if (op.Address >= blockAddress && op.Address < blockEnd) {
            covered = true;
            break;
          }
        }
        if (!covered) {
          std::ostringstream os;
          os << "p-code op at 0x" << std::hex << op.Address
             << " is outside native block ranges";
          errorMessage = os.str();
          return false;
        }
      }
    }

    BlockStarts.assign(starts.begin(), starts.end());
    for (size_t index = 0; index < BlockStarts.size(); ++index) {
      size_t start = BlockStarts[index];
      uint64_t address = blockAddressForStart(start);
      auto end = blockEndForStart(program, index, errorMessage);
      if (!end) {
        return false;
      }
      BlockEnds.push_back(*end);
      llvm::BasicBlock *block =
          llvm::BasicBlock::Create(Context, blockName(address), &Function);
      BlockForStart[start] = block;
      BlockForAddress.try_emplace(address, block);
    }
    for (uint64_t blockAddress : EmptyNativeBlockAddresses) {
      llvm::BasicBlock *block =
          llvm::BasicBlock::Create(Context, blockName(blockAddress), &Function);
      BlockForAddress.try_emplace(blockAddress, block);
    }
    return true;
  }

std::optional<size_t> PcodeLowerer::blockEndForStart(const PcodeProgram &program,
                                         size_t blockIndex,
                                         std::string &errorMessage) {
    size_t start = BlockStarts[blockIndex];
    if (!usesNativeCfg()) {
      return blockIndex + 1 < BlockStarts.size() ? BlockStarts[blockIndex + 1]
                                                 : program.Ops.size();
    }

    auto rangeIt = NativeBlockEndForStart.find(start);
    if (rangeIt == NativeBlockEndForStart.end()) {
      std::ostringstream os;
      os << "native block 0x" << std::hex << blockAddressForStart(start)
         << " is missing a block range";
      errorMessage = os.str();
      return std::nullopt;
    }

    uint64_t blockEndAddress = rangeIt->second;
    uint64_t blockStartAddress = parentBlockAddressForIndex(blockIndex);
    if (blockIndex + 1 < BlockStarts.size()) {
      size_t nextStart = BlockStarts[blockIndex + 1];
      auto nextRangeIt = NativeBlockEndForStart.find(nextStart);
      if (nextRangeIt != NativeBlockEndForStart.end() &&
          nextRangeIt->second == blockEndAddress &&
          (*CurrentProgramOps)[nextStart].Address < blockEndAddress) {
        return nextStart;
      }
    }
    size_t end = start;
    while (end < program.Ops.size() &&
           program.Ops[end].Address >= blockStartAddress &&
           program.Ops[end].Address < blockEndAddress) {
      ++end;
    }
    return end;
  }

uint64_t PcodeLowerer::blockAddressForStart(size_t start) const {
    auto it = NativeBlockAddressForStart.find(start);
    if (it != NativeBlockAddressForStart.end()) {
      return it->second;
    }
    return (*CurrentProgramOps)[start].Address;
  }

uint64_t PcodeLowerer::blockAddressForIndex(size_t blockIndex) const {
    return blockAddressForStart(BlockStarts[blockIndex]);
  }

uint64_t PcodeLowerer::parentBlockAddressForIndex(size_t blockIndex) const {
    size_t start = BlockStarts[blockIndex];
    auto it = NativeParentBlockAddressForStart.find(start);
    if (it != NativeParentBlockAddressForStart.end()) {
      return it->second;
    }
    return blockAddressForStart(start);
  }

const std::vector<uint64_t> *
  PcodeLowerer::nativeSuccessorsForBlockIndex(size_t blockIndex,
                                uint64_t &factBlockAddress) const {
    factBlockAddress = blockAddressForIndex(blockIndex);
    auto successorIt = Config.BlockSuccessors.find(factBlockAddress);
    if (successorIt != Config.BlockSuccessors.end()) {
      return &successorIt->second;
    }

    // Native CFG facts are keyed by machine block start. P-code can split that
    // block internally for instruction semantics, so internal blocks must read
    // the parent machine block's successors.
    uint64_t parentAddress = parentBlockAddressForIndex(blockIndex);
    if (parentAddress == factBlockAddress) {
      return nullptr;
    }
    successorIt = Config.BlockSuccessors.find(parentAddress);
    if (successorIt == Config.BlockSuccessors.end()) {
      return nullptr;
    }
    factBlockAddress = parentAddress;
    return &successorIt->second;
  }

bool PcodeLowerer::isInternalPcodeBlock(size_t blockIndex) const {
    return NativeInternalPcodeStarts.count(BlockStarts[blockIndex]) != 0;
  }

llvm::BasicBlock *PcodeLowerer::nextBlock(size_t blockIndex) {
    if (blockIndex + 1 >= BlockStarts.size()) {
      return nullptr;
    }
    return BlockForStart[BlockStarts[blockIndex + 1]];
  }

llvm::BasicBlock *PcodeLowerer::internalPcodeContinuation(size_t blockIndex,
                                              size_t opIndex) {
    if (!usesNativeCfg() || opIndex + 1 >= CurrentProgramOps->size()) {
      return nullptr;
    }
    auto blockIt = BlockForStart.find(opIndex + 1);
    if (blockIt == BlockForStart.end()) {
      return nullptr;
    }
    auto rangeIt = NativeBlockEndForStart.find(BlockStarts[blockIndex]);
    if (rangeIt == NativeBlockEndForStart.end()) {
      return nullptr;
    }
    uint64_t parentAddress = parentBlockAddressForIndex(blockIndex);
    uint64_t blockEnd = rangeIt->second;
    uint64_t nextAddress = (*CurrentProgramOps)[opIndex + 1].Address;
    if (nextAddress < parentAddress || nextAddress >= blockEnd) {
      return nullptr;
    }
    return blockIt->second;
  }

bool PcodeLowerer::nativeFallthroughBlock(size_t blockIndex, llvm::BasicBlock *&result,
                              std::string &errorMessage) {
    result = nullptr;
    if (isInternalPcodeBlock(blockIndex)) {
      // 指令内拆出来的 p-code 块（CMOV 等）：下一个 op 还在同一个 native 块里
      // 就继续走它；否则必须按所属 native 块的后继事实走。不能再无条件取
      // nextBlock：BlockStarts 顺序里下一个块可能属于别的 native 块
      // （hexx64 FUN_210d80 的内部块就被接到了 0x3898b 的冷块上，函数主体
      // 全部不可达，最后只剩下 8 个块）。
      size_t internalEnd = BlockEnds[blockIndex];
      if (internalEnd != 0) {
        if (llvm::BasicBlock *continuation =
                internalPcodeContinuation(blockIndex, internalEnd - 1)) {
          result = continuation;
          return true;
        }
      }
    }
    uint64_t blockAddress = parentBlockAddressForIndex(blockIndex);
    auto successorIt = Config.BlockSuccessors.find(blockAddress);
    if (successorIt == Config.BlockSuccessors.end()) {
      if (usesNativeCfg()) {
        std::ostringstream os;
        os << "native block 0x" << std::hex << blockAddress
           << " is missing successor facts";
        errorMessage = os.str();
        return false;
      }
      result = nextBlock(blockIndex);
      return true;
    }
    if (successorIt->second.empty()) {
      return true;
    }
    if (successorIt->second.size() > 1) {
      std::ostringstream os;
      os << "native block 0x" << std::hex << blockAddress << " has "
         << std::dec << successorIt->second.size()
         << " successors but no p-code terminator";
      errorMessage = os.str();
      return false;
    }
    result = blockForNativeTarget(successorIt->second.front(), errorMessage);
    return result != nullptr;
  }

bool PcodeLowerer::nativeConditionalFalseBlock(size_t blockIndex, uint64_t trueTarget,
                                   llvm::BasicBlock *fallback,
                                   llvm::BasicBlock *&result,
                                   std::string &errorMessage) {
    result = nullptr;
    if (isInternalPcodeBlock(blockIndex) && fallback != nullptr) {
      result = fallback;
      return true;
    }
    uint64_t blockAddress = blockAddressForIndex(blockIndex);
    uint64_t factBlockAddress = blockAddress;
    const std::vector<uint64_t> *successors =
        nativeSuccessorsForBlockIndex(blockIndex, factBlockAddress);
    if (successors == nullptr) {
      if (usesNativeCfg()) {
        std::ostringstream os;
        os << "native conditional block 0x" << std::hex << blockAddress
           << " is missing successor facts";
        errorMessage = os.str();
        return false;
      }
      result = usesNativeCfg() ? nullptr : fallback;
      return true;
    }

    // SLEIGH CBRANCH only records the taken target.  Native discovery already
    // knows the machine-level false edge, which is safer than assuming the next
    // p-code block is the fallthrough for sparse or out-of-order ranges.
    bool sawTrueTarget = !nativeRangesCoverAddress(trueTarget);
    std::optional<uint64_t> falseTarget;
    for (uint64_t successor : *successors) {
      if (successor == trueTarget) {
        sawTrueTarget = true;
        continue;
      }
      if (falseTarget) {
        std::ostringstream os;
        os << "native conditional block 0x" << std::hex << factBlockAddress
           << " has multiple false successors";
        errorMessage = os.str();
        return false;
      }
      falseTarget = successor;
    }

    if (!sawTrueTarget) {
      std::ostringstream os;
      os << "native conditional block 0x" << std::hex << factBlockAddress
         << " is missing true successor 0x" << trueTarget;
      errorMessage = os.str();
      return false;
    }
    if (falseTarget) {
      result = blockForNativeTarget(*falseTarget, errorMessage);
      return result != nullptr;
    }
    if (usesNativeCfg()) {
      std::ostringstream os;
      os << "native conditional block 0x" << std::hex << blockAddress
         << " is missing false successor for true target 0x" << trueTarget;
      errorMessage = os.str();
      return false;
    }
    result = fallback;
    return true;
  }

bool PcodeLowerer::nativeEmptyBlockSuccessor(uint64_t blockAddress,
                                 llvm::BasicBlock *&result,
                                 std::string &errorMessage) {
    result = nullptr;
    auto successorIt = Config.BlockSuccessors.find(blockAddress);
    if (successorIt == Config.BlockSuccessors.end()) {
      if (usesNativeCfg()) {
        std::ostringstream os;
        os << "empty native block 0x" << std::hex << blockAddress
           << " is missing successor facts";
        errorMessage = os.str();
        return false;
      }
      return true;
    }
    if (successorIt->second.empty()) {
      return true;
    }
    if (successorIt->second.size() != 1) {
      std::ostringstream os;
      os << "empty native block 0x" << std::hex << blockAddress
         << " has multiple successors";
      errorMessage = os.str();
      return false;
    }
    result = blockForNativeTarget(successorIt->second.front(), errorMessage);
    return result != nullptr;
  }

bool PcodeLowerer::nativeIndirectBranchSuccessor(
      size_t blockIndex,
      std::vector<std::pair<uint64_t, llvm::BasicBlock *>> &result,
      std::string &errorMessage) {
    result.clear();
    if (!usesNativeCfg()) {
      return true;
    }

    uint64_t blockAddress = blockAddressForIndex(blockIndex);
    uint64_t factBlockAddress = blockAddress;
    const std::vector<uint64_t> *successors =
        nativeSuccessorsForBlockIndex(blockIndex, factBlockAddress);
    if (successors == nullptr) {
      std::ostringstream os;
      os << "native indirect branch block 0x" << std::hex << blockAddress
         << " is missing successor facts";
      errorMessage = os.str();
      return false;
    }
    if (successors->empty()) {
      return true;
    }
    for (uint64_t successor : *successors) {
      llvm::BasicBlock *block = blockForNativeTarget(successor, errorMessage);
      if (block == nullptr) {
        return false;
      }
      result.push_back({successor, block});
    }
    return true;
  }

llvm::BasicBlock *PcodeLowerer::blockForTarget(uint64_t address) {
    auto it = BlockForAddress.find(address);
    if (it != BlockForAddress.end()) {
      return it->second;
    }

    auto *block =
        llvm::BasicBlock::Create(Context, blockName(address), &Function);
    BlockForAddress[address] = block;
    ExternalTargetBlocks.push_back(block);
    return block;
  }

llvm::BasicBlock *PcodeLowerer::blockForNativeTarget(uint64_t address,
                                         std::string &errorMessage) {
    auto it = BlockForAddress.find(address);
    if (it != BlockForAddress.end()) {
      return it->second;
    }

    std::ostringstream os;
    os << "native branch target 0x" << std::hex << address
       << " is missing a native block";
    if (CurrentNativeBlockAddress) {
      os << " (from block 0x" << *CurrentNativeBlockAddress << ")";
    }
    errorMessage = os.str();
    return nullptr;
  }

std::optional<uint64_t>
PcodeLowerer::resolveOrphanBranchTarget(size_t opIndex,
                                        uint64_t target) const {
    if (!usesNativeCfg() || CurrentProgramOps == nullptr ||
        opIndex >= CurrentProgramOps->size()) {
      return std::nullopt;
    }
    std::optional<std::pair<uint64_t, uint64_t>> range =
        nativeRangeForAddress((*CurrentProgramOps)[opIndex].Address);
    if (!range) {
      return std::nullopt;
    }
    const uint64_t blockAddress = range->first;
    const uint64_t blockEnd = range->second;
    // 只处理落在同一个 native block 内部的指令级目标；跨块目标沿用原有逻辑。
    if (target <= blockAddress || target >= blockEnd) {
      return std::nullopt;
    }
    if (BlockForAddress.count(target) != 0) {
      return std::nullopt;
    }
    // 目标地址之后到块尾之间只要还有 p-code，就不能当成“落在纯填充上”。
    for (const PcodeOpView &op : *CurrentProgramOps) {
      if (op.Address >= target && op.Address < blockEnd) {
        return std::nullopt;
      }
    }
    // 只有块尾就是唯一后继时，“继续执行”的落点才没有歧义。
    auto successorsIt = Config.BlockSuccessors.find(blockAddress);
    if (successorsIt == Config.BlockSuccessors.end() ||
        successorsIt->second.size() != 1) {
      return std::nullopt;
    }
    const uint64_t successor = successorsIt->second.front();
    if (successor != blockEnd || BlockForAddress.count(successor) == 0) {
      return std::nullopt;
    }
    return successor;
}

bool PcodeLowerer::isInternalPcodeTarget(size_t blockIndex, llvm::BasicBlock *targetBlock) {
    if (targetBlock == nullptr || !usesNativeCfg()) {
      return false;
    }
    for (size_t start : NativeInternalPcodeStarts) {
      auto blockIt = BlockForStart.find(start);
      if (blockIt == BlockForStart.end() || blockIt->second != targetBlock) {
        continue;
      }
      auto parentIt = NativeParentBlockAddressForStart.find(start);
      return parentIt != NativeParentBlockAddressForStart.end() &&
             parentIt->second == parentBlockAddressForIndex(blockIndex);
    }
    return false;
  }

bool PcodeLowerer::nativeDirectBranchTarget(size_t blockIndex, uint64_t target,
                                llvm::BasicBlock *targetBlock,
                                std::string &errorMessage) {
    if (!usesNativeCfg() || isInternalPcodeTarget(blockIndex, targetBlock)) {
      return true;
    }
    auto targetBlockIt = BlockForAddress.find(target);
    if (targetBlockIt == BlockForAddress.end() ||
        targetBlockIt->second != targetBlock) {
      std::ostringstream os;
      os << "native branch target 0x" << std::hex << target
         << " is missing a native block (from block 0x"
         << blockAddressForIndex(blockIndex) << ")";
      errorMessage = os.str();
      return false;
    }
    uint64_t blockAddress = blockAddressForIndex(blockIndex);
    uint64_t factBlockAddress = blockAddress;
    const std::vector<uint64_t> *successors =
        nativeSuccessorsForBlockIndex(blockIndex, factBlockAddress);
    if (successors == nullptr) {
      std::ostringstream os;
      os << "native direct branch block 0x" << std::hex << blockAddress
         << " is missing successor facts";
      errorMessage = os.str();
      return false;
    }
    if (std::find(successors->begin(), successors->end(), target) !=
        successors->end()) {
      return true;
    }
    std::ostringstream os;
    os << "native direct branch block 0x" << std::hex << factBlockAddress
       << " is missing successor 0x" << target;
    errorMessage = os.str();
    return false;
  }

bool PcodeLowerer::nativeConditionalTrueTarget(size_t blockIndex, uint64_t target,
                                   llvm::BasicBlock *targetBlock,
                                   std::string &errorMessage) {
    if (!usesNativeCfg() || !nativeRangesCoverAddress(target)) {
      return true;
    }
    return nativeDirectBranchTarget(blockIndex, target, targetBlock,
                                    errorMessage);
  }

namespace {

bool isBitScanMnemonic(llvm::StringRef mnemonic, bool &isBsf) {
  if (mnemonic.equals_insensitive("BSR")) {
    isBsf = false;
    return true;
  }
  if (mnemonic.equals_insensitive("BSF")) {
    isBsf = true;
    return true;
  }
  return false;
}

bool isZfRegisterVarnode(const VarnodeView &varnode) {
  if (!varnode.IsRegister) {
    return false;
  }
  if (varnode.RegisterName && *varnode.RegisterName == "ZF") {
    return true;
  }
  return varnode.Space == "register" && varnode.Offset == 0x206 &&
         varnode.Size == 1;
}

bool isConstZeroVarnode(const VarnodeView &varnode) {
  return varnode.Space == "const" && varnode.Offset == 0;
}

const PcodeOpView *findUniqueProducer(const PcodeProgram &program, size_t start,
                                      size_t end, const VarnodeView &target) {
  for (size_t index = start; index < end; ++index) {
    const PcodeOpView &op = program.Ops[index];
    if (op.Output && op.Output->Space == "unique" &&
        PcodeLowerer::sameVarnode(*op.Output, target)) {
      return &op;
    }
  }
  return nullptr;
}

} // namespace

// 识别同一机器指令（相同 op.Address）的 BSR/BSF p-code 组，记录源/目的
// 寄存器、位宽和指令内的 done 块；其余非终结符 p-code 全部压掉，由首个
// 指令内 CBRANCH 处的 lowerBitScan 一次性生成语义。
void PcodeLowerer::prepareBitScanGroups(const PcodeProgram &program) {
  BitScanGroups.clear();
  if (program.Ops.empty()) {
    return;
  }

  std::map<uint64_t, size_t> firstOpForAddress;
  for (size_t index = 0; index < program.Ops.size(); ++index) {
    firstOpForAddress.try_emplace(program.Ops[index].Address, index);
  }

  for (size_t start = 0; start < program.Ops.size();) {
    size_t end = start + 1;
    while (end < program.Ops.size() &&
           program.Ops[end].Address == program.Ops[start].Address) {
      ++end;
    }
    bool isBsf = false;
    llvm::StringRef mnemonic;
    for (size_t index = start; index < end; ++index) {
      if (!program.Ops[index].Mnemonic.empty()) {
        mnemonic = program.Ops[index].Mnemonic;
        break;
      }
    }
    if (!isBitScanMnemonic(mnemonic, isBsf)) {
      start = end;
      continue;
    }

    std::optional<size_t> firstTerminator;
    for (size_t index = start; index < end; ++index) {
      if (isTerminator(program.Ops[index].Opcode)) {
        firstTerminator = index;
        break;
      }
    }
    if (!firstTerminator) {
      start = end;
      continue;
    }

    std::optional<size_t> doneIndex;
    const PcodeOpView &firstTerm = program.Ops[*firstTerminator];
    if (auto target = directTarget(firstTerm, 0)) {
      auto targetIt = firstOpForAddress.find(*target);
      if (targetIt != firstOpForAddress.end()) {
        doneIndex = targetIt->second;
      }
    } else if (auto targetIndex =
                   relativeTargetIndex(*firstTerminator, firstTerm, 0,
                                       program.Ops.size())) {
      doneIndex = *targetIndex;
    }
    if (!doneIndex || *doneIndex <= start || *doneIndex >= end ||
        BlockForStart.find(*doneIndex) == BlockForStart.end()) {
      start = end;
      continue;
    }

    // ZF 是 1 字节寄存器，p-code 的 ZF = (src == 0) 直接以 ZF 为输出；
    // 也容忍经一层 temp COPY 再写回 ZF 的形态。
    const PcodeOpView *equality = nullptr;
    VarnodeView zeroFlag;
    for (size_t index = start; index < end && equality == nullptr; ++index) {
      const PcodeOpView &op = program.Ops[index];
      if (!op.Output || !isZfRegisterVarnode(*op.Output)) {
        continue;
      }
      if (op.Opcode == PcodeOpcode::IntEqual) {
        equality = &op;
        zeroFlag = *op.Output;
        break;
      }
      if (op.Opcode == PcodeOpcode::Copy && op.Inputs.size() == 1) {
        VarnodeView current = op.Inputs[0];
        for (int depth = 0; depth < 4 && current.Space == "unique";
             ++depth) {
          const PcodeOpView *producer =
              findUniqueProducer(program, start, end, current);
          if (producer == nullptr) {
            break;
          }
          if (producer->Opcode == PcodeOpcode::IntEqual) {
            equality = producer;
            zeroFlag = *op.Output;
            break;
          }
          if (producer->Opcode == PcodeOpcode::Copy &&
              producer->Inputs.size() == 1) {
            current = producer->Inputs[0];
            continue;
          }
          break;
        }
      }
    }
    if (equality == nullptr || equality->Inputs.size() != 2) {
      start = end;
      continue;
    }

    VarnodeView source;
    bool foundSource = false;
    if (isConstZeroVarnode(equality->Inputs[1]) &&
        !isConstZeroVarnode(equality->Inputs[0])) {
      source = equality->Inputs[0];
      foundSource = true;
    } else if (isConstZeroVarnode(equality->Inputs[0]) &&
               !isConstZeroVarnode(equality->Inputs[1])) {
      source = equality->Inputs[1];
      foundSource = true;
    }
    if (!foundSource ||
        (source.Size != 2 && source.Size != 4 && source.Size != 8)) {
      start = end;
      continue;
    }

    // 目的寄存器：done 块里的 RegW = COPY bitIndex（W 与源位宽一致）。
    const PcodeOpView *destinationOp = nullptr;
    for (int pass = 0; pass < 2 && destinationOp == nullptr; ++pass) {
      size_t begin = pass == 0 ? *doneIndex : start;
      for (size_t index = begin; index < end; ++index) {
        const PcodeOpView &op = program.Ops[index];
        if (op.Opcode != PcodeOpcode::Copy || !op.Output ||
            op.Inputs.size() != 1 || !op.Output->IsRegister ||
            isZfRegisterVarnode(*op.Output) ||
            op.Output->Size != source.Size) {
          continue;
        }
        destinationOp = &op;
        break;
      }
    }
    if (destinationOp == nullptr) {
      start = end;
      continue;
    }

    BitScanGroupSpec spec;
    spec.Start = start;
    spec.End = end;
    spec.FirstTerminator = *firstTerminator;
    spec.DoneIndex = *doneIndex;
    spec.IsBsf = isBsf;
    spec.Source = source;
    spec.Destination = *destinationOp->Output;
    spec.DestinationReg = spec.Destination;
    spec.ZeroFlag = zeroFlag;

    // x86-64 的 32/16 位目的寄存器写落在 64 位寄存器低位；读写都用覆盖它的
    // 最大寄存器，才能做到 src == 0 保留高 32/48 位、非零时按 32 位写零扩展。
    if (spec.Destination.IsRegister) {
      uint32_t bestSize = spec.Destination.Size;
      for (const RegisterInfo &reg : program.Registers) {
        if (reg.Space != spec.Destination.Space ||
            reg.Offset != spec.Destination.Offset ||
            reg.Size <= bestSize ||
            reg.Offset + reg.Size <
                spec.Destination.Offset + spec.Destination.Size) {
          continue;
        }
        VarnodeView candidate;
        candidate.Space = reg.Space;
        candidate.Offset = reg.Offset;
        candidate.Size = reg.Size;
        candidate.IsRegister = true;
        candidate.RegisterName = reg.Name;
        spec.DestinationReg = std::move(candidate);
        bestSize = reg.Size;
      }
    }

    // 收集计算源操作数所需的指令内 producer（内存操作数的地址计算与 LOAD）。
    std::set<size_t> neededSourceOps;
    std::vector<VarnodeView> worklist;
    worklist.push_back(spec.Source);
    while (!worklist.empty()) {
      VarnodeView current = worklist.back();
      worklist.pop_back();
      if (current.Space != "unique") {
        continue;
      }
      for (size_t index = start; index < end; ++index) {
        const PcodeOpView &op = program.Ops[index];
        if (!op.Output || op.Output->Space != "unique" ||
            !sameVarnode(*op.Output, current)) {
          continue;
        }
        if (neededSourceOps.insert(index).second) {
          for (const VarnodeView &input : op.Inputs) {
            worklist.push_back(input);
          }
        }
        break;
      }
    }
    spec.SourceOps.assign(neededSourceOps.begin(), neededSourceOps.end());
    bool sourceOpsOk = true;
    for (size_t index : spec.SourceOps) {
      const PcodeOpView &op = program.Ops[index];
      if (isTerminator(op.Opcode) ||
          (op.Output && op.Output->IsRegister)) {
        sourceOpsOk = false;
        break;
      }
    }
    if (!sourceOpsOk) {
      start = end;
      continue;
    }

    for (size_t index = start; index < end; ++index) {
      if (!isTerminator(program.Ops[index].Opcode)) {
        SuppressedPcodeOpIndices.insert(index);
      }
    }
    BitScanGroups.emplace(start, std::move(spec));
    start = end;
  }
}

const PcodeLowerer::BitScanGroupSpec *
PcodeLowerer::bitScanGroupForOp(size_t opIndex) const {
  auto it = BitScanGroups.upper_bound(opIndex);
  if (it == BitScanGroups.begin()) {
    return nullptr;
  }
  --it;
  if (opIndex < it->second.End) {
    return &it->second;
  }
  return nullptr;
}

bool PcodeLowerer::lowerBitScan(const BitScanGroupSpec &spec,
                                std::string &errorMessage) {
  if (CurrentProgram == nullptr) {
    errorMessage = "bit scan lowering has no current program";
    return false;
  }
  const PcodeProgram &program = *CurrentProgram;
  for (size_t index : spec.SourceOps) {
    if (!lowerOp(program.Ops[index], errorMessage)) {
      return false;
    }
  }

  uint32_t sourceBytes = spec.Source.Size;
  llvm::Type *sourceType = intType(sourceBytes);
  llvm::Value *source = resize(read(spec.Source), sourceBytes);
  llvm::Value *isZero = Builder.CreateICmpEQ(
      source, llvm::ConstantInt::get(sourceType, 0),
      "notdec.bitscan.iszero");

  llvm::Intrinsic::ID intrinsicId =
      spec.IsBsf ? llvm::Intrinsic::cttz : llvm::Intrinsic::ctlz;
  llvm::Function *intrinsic = llvm::Intrinsic::getOrInsertDeclaration(
      &Module, intrinsicId, {sourceType});
  llvm::Value *index =
      Builder.CreateCall(intrinsic,
                         {source, llvm::ConstantInt::getTrue(Context)},
                         spec.IsBsf ? "notdec.bsf.index"
                                    : "notdec.bsr.index");
  if (!spec.IsBsf) {
    index = Builder.CreateSub(
        llvm::ConstantInt::get(sourceType, bitWidth(sourceBytes) - 1), index,
        "notdec.bsr.bit");
  }

  llvm::Value *oldDestination = read(spec.DestinationReg);
  llvm::Value *newDestination = resize(index, spec.DestinationReg.Size);
  if (spec.DestinationReg.Size > spec.Destination.Size &&
      !(spec.Destination.Size == 4 && spec.DestinationReg.Size == 8)) {
    // x86-64 的 16 位写保留目的寄存器高 48 位；只有 32 位写按 x86-64
    // 规则清零高 32 位（上面 resize 的 zext 已经完成）。
    unsigned fullBits = bitWidth(spec.DestinationReg.Size);
    unsigned lowBits = bitWidth(spec.Destination.Size);
    llvm::APInt keepMask =
        llvm::APInt::getHighBitsSet(fullBits, fullBits - lowBits);
    llvm::Value *kept = Builder.CreateAnd(
        oldDestination,
        llvm::ConstantInt::get(intType(spec.DestinationReg.Size), keepMask));
    newDestination = Builder.CreateOr(kept, newDestination);
  }
  llvm::Value *selected = Builder.CreateSelect(
      isZero, oldDestination, newDestination, "notdec.bitscan.dst");
  write(spec.DestinationReg, selected);

  llvm::Value *zeroFlagValue = resize(isZero, spec.ZeroFlag.Size);
  write(spec.ZeroFlag, zeroFlagValue);

  auto doneIt = BlockForStart.find(spec.DoneIndex);
  if (doneIt == BlockForStart.end()) {
    errorMessage = "bit scan done block is missing";
    return false;
  }
  Builder.CreateBr(doneIt->second);
  return true;
}

// 选出需要物化为 alloca 的 unique 区间：同一 native 块内部、由指令内
// CBRANCH/BRANCH 边构成的循环（bsr/bsf 的 <start> 回边）里被读写过的
// unique。块按 op 顺序线性 lowering，循环头先于回边体生成，头部的读若走
// SSA 缓存只能看到回边之前的初始定义（bsr 的 count 恒为 63），回边定义
// 又喂不回去（phi 来不及生成），整条指令变成死循环 + 常量结果。把这些
// 槽位改走入口 alloca 的 load/store，lowering 结束后 PromoteMemToReg
// 会把回边值正确提成循环头 phi。单块/无环内部块（CMOV 等菱形）保持原有
// SSA 缓存快速路径不变。
void PcodeLowerer::prepareMaterializedUniques(const PcodeProgram &program) {
  MaterializedUniqueSlots.clear();
  prepareBitScanGroups(program);
  if (!usesNativeCfg() || BlockStarts.size() < 2) {
    return;
  }

  const size_t segCount = BlockStarts.size();
  std::map<uint64_t, size_t> firstOpForAddress;
  for (size_t index = 0; index < program.Ops.size(); ++index) {
    firstOpForAddress.try_emplace(program.Ops[index].Address, index);
  }
  auto inX87Group = [&](size_t opIndex) {
    auto it = X87Groups.upper_bound(opIndex);
    if (it == X87Groups.begin()) {
      return false;
    }
    --it;
    return opIndex < it->second.End;
  };
  auto segmentForOp = [&](size_t opIndex) -> std::optional<size_t> {
    auto it = std::upper_bound(BlockStarts.begin(), BlockStarts.end(), opIndex);
    if (it == BlockStarts.begin()) {
      return std::nullopt;
    }
    --it;
    size_t seg = static_cast<size_t>(it - BlockStarts.begin());
    if (opIndex < BlockEnds[seg]) {
      return seg;
    }
    return std::nullopt;
  };

  // 段间边只保留同一 native 父块内部的边（指令内分支/直通），native 级
  // 跳转不进图，避免把机器循环里的普通临时量全部误物化。
  std::vector<std::vector<size_t>> successors(segCount);
  for (size_t seg = 0; seg < segCount; ++seg) {
    size_t end = BlockEnds[seg];
    auto addEdge = [&](size_t target) {
      if (parentBlockAddressForIndex(target) ==
              parentBlockAddressForIndex(seg) &&
          std::find(successors[seg].begin(), successors[seg].end(), target) ==
              successors[seg].end()) {
        successors[seg].push_back(target);
      }
    };
    auto fallthrough = [&]() {
      if (end < program.Ops.size()) {
        if (auto target = segmentForOp(end)) {
          addEdge(*target);
        }
      }
    };
    bool terminated = false;
    if (end > BlockStarts[seg]) {
      size_t lastIndex = end - 1;
      const PcodeOpView &last = program.Ops[lastIndex];
      if (isTerminator(last.Opcode) && !inX87Group(lastIndex)) {
        terminated = true;
        if (last.Opcode == PcodeOpcode::Branch ||
            last.Opcode == PcodeOpcode::CBranch) {
          std::optional<size_t> targetSeg;
          if (auto target = directTarget(last, 0)) {
            auto it = firstOpForAddress.find(*target);
            if (it != firstOpForAddress.end()) {
              targetSeg = segmentForOp(it->second);
            }
          } else if (auto targetIndex = relativeTargetIndex(
                         lastIndex, last, 0, program.Ops.size())) {
            targetSeg = segmentForOp(*targetIndex);
          }
          if (targetSeg) {
            addEdge(*targetSeg);
          }
        }
        if (last.Opcode == PcodeOpcode::CBranch) {
          fallthrough();
        }
      }
    }
    if (!terminated) {
      fallthrough();
    }
  }

  // 找出父块内图中的环上段（段能经内部边回到自身）。
  std::map<uint64_t, std::vector<size_t>> byParent;
  for (size_t seg = 0; seg < segCount; ++seg) {
    byParent[parentBlockAddressForIndex(seg)].push_back(seg);
  }
  std::vector<char> cyclic(segCount, 0);
  for (auto &[parent, segs] : byParent) {
    (void)parent;
    for (size_t seg : segs) {
      std::set<size_t> seen;
      std::vector<size_t> stack(successors[seg].begin(), successors[seg].end());
      while (!stack.empty()) {
        size_t node = stack.back();
        stack.pop_back();
        if (node == seg) {
          cyclic[seg] = 1;
          break;
        }
        if (!seen.insert(node).second) {
          continue;
        }
        for (size_t next : successors[node]) {
          stack.push_back(next);
        }
      }
    }
  }

  struct Interval {
    uint64_t Begin = 0;
    uint64_t End = 0;
  };
  std::vector<Interval> intervals;
  auto addInterval = [&](const VarnodeView &varnode) {
    if (varnode.Space == "unique" && varnode.Size > 0) {
      uint64_t end = varnode.Offset + varnode.Size;
      if (end < varnode.Offset) {
        end = static_cast<uint64_t>(-1);
      }
      intervals.push_back({varnode.Offset, end});
    }
  };
  for (size_t seg = 0; seg < segCount; ++seg) {
    if (!cyclic[seg]) {
      continue;
    }
    for (size_t index = BlockStarts[seg]; index < BlockEnds[seg]; ++index) {
      if (SuppressedPcodeOpIndices.count(index) != 0 || inX87Group(index) ||
          bitScanGroupForOp(index) != nullptr) {
        continue;
      }
      const PcodeOpView &op = program.Ops[index];
      if (op.Output) {
        addInterval(*op.Output);
      }
      for (const VarnodeView &input : op.Inputs) {
        addInterval(input);
      }
    }
  }
  if (intervals.empty()) {
    return;
  }

  // 合并重叠区间：同一 unique 临时量可能整值写、子切片读，物化后必须共用
  // 同一个 alloca（子切片访问走 load/移位或 RMW）。不相交的区间各成一格。
  std::sort(intervals.begin(), intervals.end(),
            [](const Interval &lhs, const Interval &rhs) {
              return lhs.Begin < rhs.Begin ||
                     (lhs.Begin == rhs.Begin && lhs.End < rhs.End);
            });
  std::vector<Interval> merged;
  for (const Interval &interval : intervals) {
    if (!merged.empty() && interval.Begin < merged.back().End) {
      merged.back().End = std::max(merged.back().End, interval.End);
    } else {
      merged.push_back(interval);
    }
  }

  llvm::BasicBlock &entryBlock = Function.getEntryBlock();
  llvm::IRBuilder<> allocBuilder(&entryBlock, entryBlock.getFirstInsertionPt());
  for (const Interval &interval : merged) {
    uint32_t size = static_cast<uint32_t>(interval.End - interval.Begin);
    VarnodeView slotVarnode;
    slotVarnode.Space = "unique";
    slotVarnode.Offset = interval.Begin;
    slotVarnode.Size = size;
    llvm::AllocaInst *alloca = allocBuilder.CreateAlloca(
        intType(size), nullptr, "notdec." + valueName(slotVarnode));
    MaterializedUniqueSlots.push_back(
        {interval.Begin, size, alloca});
  }
}

llvm::BasicBlock *
  PcodeLowerer::tailJumpBlockForKnownFunction(uint64_t address,
                                const std::string &calleeName) {
    auto it = TailJumpBlockForAddress.find(address);
    if (it != TailJumpBlockForAddress.end()) {
      return it->second;
    }

    llvm::BasicBlock *currentBlock = Builder.GetInsertBlock();
    auto *block =
        llvm::BasicBlock::Create(Context, "tail_" + blockName(address),
                                 &Function);
    TailJumpBlockForAddress[address] = block;

    Builder.SetInsertPoint(block);
    lowerKnownVoidTailJump(calleeName);
    Builder.SetInsertPoint(currentBlock);
    return block;
  }

llvm::BasicBlock *PcodeLowerer::blockForRelativeTarget(size_t opIndex,
                                           const PcodeOpView &op,
                                           size_t inputIndex,
                                           std::string &errorMessage) {
    auto targetIndex = relativeTargetIndex(opIndex, op, inputIndex,
                                           CurrentProgramOps->size());
    if (!targetIndex) {
      return nullptr;
    }
    auto it = BlockForStart.find(*targetIndex);
    if (it != BlockForStart.end()) {
      if (usesNativeCfg()) {
        uint64_t targetAddress = (*CurrentProgramOps)[*targetIndex].Address;
        uint64_t targetBlockAddress = blockAddressForStart(*targetIndex);
        if (targetBlockAddress != targetAddress) {
          std::ostringstream os;
          os << "native relative branch target 0x" << std::hex
             << targetAddress << " is missing a native block";
          errorMessage = os.str();
          return nullptr;
        }
      }
      return it->second;
    }
    if (usesNativeCfg()) {
      std::ostringstream os;
      os << "native relative branch target 0x" << std::hex
         << (*CurrentProgramOps)[*targetIndex].Address
         << " is missing a native block";
      errorMessage = os.str();
      return nullptr;
    }
    return blockForTarget((*CurrentProgramOps)[*targetIndex].Address);
  }

llvm::BasicBlock *PcodeLowerer::exitBlock() {
    if (!ExitBlock) {
      ExitBlock = llvm::BasicBlock::Create(Context, "notdec_exit", &Function);
      ExternalTargetBlocks.push_back(ExitBlock);
    }
    return ExitBlock;
  }

llvm::BasicBlock *PcodeLowerer::nativeIndirectSwitchDefaultBlock(uint64_t blockAddress) {
    // Native successor facts are authoritative here; a missing switch case is
    // a bad fact or unsupported dynamic path, not a normal function return.
    std::ostringstream name;
    name << "native_indirect_default_" << std::hex << blockAddress;
    llvm::BasicBlock *block =
        llvm::BasicBlock::Create(Context, name.str(), &Function);
    llvm::IRBuilder<> trapBuilder(block);
    llvm::Function *trap = llvm::Intrinsic::getOrInsertDeclaration(
        &Module, llvm::Intrinsic::trap);
    trapBuilder.CreateCall(trap);
    trapBuilder.CreateUnreachable();
    return block;
  }

llvm::Value *PcodeLowerer::asCondition(llvm::Value *value) {
    if (value->getType()->isIntegerTy(1)) {
      return value;
    }
    return Builder.CreateICmpNE(value,
                                llvm::ConstantInt::get(value->getType(), 0));
  }

bool PcodeLowerer::lowerTerminator(size_t blockIndex, size_t opIndex, const PcodeOpView &op,
                       llvm::BasicBlock *fallthrough,
                       std::string &errorMessage) {
    if (const BitScanGroupSpec *spec = bitScanGroupForOp(opIndex)) {
      if (opIndex == spec->FirstTerminator) {
        return lowerBitScan(*spec, errorMessage);
      }
      auto doneIt = BlockForStart.find(spec->DoneIndex);
      if (doneIt == BlockForStart.end()) {
        errorMessage = "bit scan done block is missing";
        return false;
      }
      // 其余指令内循环块已经被入口块直接跳到 done 旁路，保持不可达但
      // 有合法终结符即可，随后 EliminateUnreachableBlocks 会删掉它们。
      Builder.CreateBr(doneIt->second);
      return true;
    }
    switch (op.Opcode) {
    case PcodeOpcode::Branch: {
      if (!requireInputCount(op, 1, errorMessage)) {
        return false;
      }
      auto target = directTarget(op, 0);
      if (target) {
        if (auto resolved = resolveOrphanBranchTarget(opIndex, *target)) {
          target = *resolved;
        }
        auto blockIt = BlockForAddress.find(*target);
        if (blockIt == BlockForAddress.end()) {
          ResolvedCallTarget resolved =
              pcodeAddressResolver(Config).resolveTailBranch(*target);
          if (resolved.TargetKind ==
                  ResolvedCallTarget::Kind::ExternalFunction ||
              resolved.TargetKind ==
                  ResolvedCallTarget::Kind::InternalFunction) {
            return lowerKnownVoidTailJump(resolved.Name);
          }
          if (usesNativeCfg()) {
            if (!nativeRangesCoverAddress(*target)) {
              return lowerKnownVoidTailJump(addressFunctionName(*target));
            }
            (void)blockForNativeTarget(*target, errorMessage);
            return false;
          }
        }
        llvm::BasicBlock *targetBlock =
            blockIt != BlockForAddress.end() ? blockIt->second
                                             : blockForTarget(*target);
        if (!nativeDirectBranchTarget(blockIndex, *target, targetBlock,
                                      errorMessage)) {
          return false;
        }
        Builder.CreateBr(targetBlock);
        return true;
      }
      auto relativeIndex =
          relativeTargetIndex(opIndex, op, 0, CurrentProgramOps->size());
      llvm::BasicBlock *relativeTarget =
          relativeIndex ? blockForRelativeTarget(opIndex, op, 0, errorMessage)
                        : nullptr;
      if (relativeTarget == nullptr || !relativeIndex) {
        if (errorMessage.empty()) {
          errorMessage = "BRANCH target must be direct ram or relative const";
        }
        return false;
      }
      uint64_t relativeAddress = (*CurrentProgramOps)[*relativeIndex].Address;
      if (!nativeDirectBranchTarget(blockIndex, relativeAddress, relativeTarget,
                                    errorMessage)) {
        return false;
      }
      Builder.CreateBr(relativeTarget);
      return true;
    }

    case PcodeOpcode::CBranch: {
      if (!requireInputCount(op, 2, errorMessage)) {
        return false;
      }
      auto target = directTarget(op, 0);
      llvm::BasicBlock *trueBlock = nullptr;
      std::optional<uint64_t> trueAddress;
      if (target) {
        if (auto resolved = resolveOrphanBranchTarget(opIndex, *target)) {
          target = *resolved;
        }
        trueAddress = *target;
        if (usesNativeCfg()) {
          if (auto blockIt = BlockForAddress.find(*target);
              blockIt != BlockForAddress.end()) {
            trueBlock = blockIt->second;
          } else if (auto resolved =
                         pcodeAddressResolver(Config).resolveTailBranch(*target);
                     resolved.TargetKind ==
                             ResolvedCallTarget::Kind::ExternalFunction ||
                         resolved.TargetKind ==
                             ResolvedCallTarget::Kind::InternalFunction) {
            trueBlock = tailJumpBlockForKnownFunction(*target, resolved.Name);
          } else if (!nativeRangesCoverAddress(*target)) {
            trueBlock = tailJumpBlockForKnownFunction(
                *target, addressFunctionName(*target));
          } else {
            trueBlock = blockForNativeTarget(*target, errorMessage);
          }
        } else {
          trueBlock = blockForTarget(*target);
        }
        if (trueBlock == nullptr) {
          return false;
        }
      } else {
        auto targetIndex = relativeTargetIndex(opIndex, op, 0,
                                               CurrentProgramOps->size());
        if (targetIndex) {
          trueAddress = (*CurrentProgramOps)[*targetIndex].Address;
          trueBlock =
              blockForRelativeTarget(opIndex, op, 0, errorMessage);
        }
      }
      if (trueBlock == nullptr) {
        if (errorMessage.empty()) {
          errorMessage = "CBRANCH target must be direct ram or relative const";
        }
        return false;
      }
      llvm::BasicBlock *falseBlock = fallthrough;
      if (trueAddress) {
        if (!nativeConditionalTrueTarget(blockIndex, *trueAddress, trueBlock,
                                         errorMessage)) {
          return false;
        }
        if (llvm::BasicBlock *internalContinuation =
                internalPcodeContinuation(blockIndex, opIndex)) {
          falseBlock = internalContinuation;
        } else {
          llvm::BasicBlock *nativeFalseBlock = nullptr;
          if (!nativeConditionalFalseBlock(blockIndex, *trueAddress, falseBlock,
                                           nativeFalseBlock, errorMessage)) {
            return false;
          }
          falseBlock = nativeFalseBlock;
        }
      }
      if (falseBlock == nullptr) {
        if (usesNativeCfg()) {
          std::ostringstream os;
          os << "native conditional block 0x" << std::hex
             << blockAddressForIndex(blockIndex)
             << " is missing false successor";
          if (trueAddress) {
            os << " for true target 0x" << *trueAddress;
          }
          errorMessage = os.str();
          return false;
        }
        falseBlock = exitBlock();
      }
      Builder.CreateCondBr(asCondition(read(op.Inputs[1])), trueBlock,
                           falseBlock);
      return true;
    }

    case PcodeOpcode::BranchInd:
      if (!requireInputCount(op, 1, errorMessage)) {
        return false;
      }
      if (auto gotAddress = sourceRam(op.Inputs[0])) {
        ResolvedIndirectSlot slot =
            pcodeAddressResolver(Config).resolveIndirectSlot(*gotAddress);
        if (slot.SlotKind == ResolvedIndirectSlot::Kind::ExternalFunction ||
            slot.SlotKind ==
                ResolvedIndirectSlot::Kind::RelroInternalFunction) {
          return lowerKnownVoidTailJump(slot.Name);
        }
      }
      if (usesNativeCfg()) {
        std::vector<std::pair<uint64_t, llvm::BasicBlock *>> successors;
        if (!nativeIndirectBranchSuccessor(blockIndex, successors,
                                           errorMessage)) {
          return false;
        }
        if (successors.size() == 1) {
          Builder.CreateBr(successors.front().second);
          return true;
        }
        if (successors.empty()) {
          return lowerUnknownVoidIndirectTailJump(op.Inputs[0]);
        }
        if (!successors.empty()) {
          llvm::Value *target = resize(read(op.Inputs[0]), pointerByteSize());
          auto *switchInst =
              Builder.CreateSwitch(target,
                                   nativeIndirectSwitchDefaultBlock(
                                       blockAddressForIndex(blockIndex)),
                                   successors.size());
          for (const auto &[address, successor] : successors) {
            switchInst->addCase(
                llvm::cast<llvm::ConstantInt>(
                    llvm::ConstantInt::get(target->getType(), address)),
                successor);
          }
          return true;
        }
      }
      Builder.CreateBr(exitBlock());
      return true;

    case PcodeOpcode::Return:
      if (!requireInputCount(op, 1, errorMessage)) {
        return false;
      }
      Builder.CreateRetVoid();
      return true;

    default:
      errorMessage = "not a terminator opcode: " + op.OpcodeName;
      return false;
    }
  }

} // namespace notdec::bin2llvm
