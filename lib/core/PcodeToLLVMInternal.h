#include "notdec-bin2llvm/core/PcodeToLLVM.h"
#include "notdec-bin2llvm/intrinsics/NativeX87Intrinsic.h"
#include "notdec-bin2llvm/core/RegisterStorage.h"

#include "core/NotDecIntrinsics.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>


namespace notdec::bin2llvm {

  enum class X87WindowKind {
    // Library-managed instruction: FPU environment (fnstsw/fnstcw/fldcw/
    // fstenv/fldenv) and fprem.  The library owns the FPU environment and the
    // ST2..ST7 state; see lowerX87Library.
    Library,
    // fld/fild/fldz/fld1/fld %st(i): push a value onto the x87 stack.
    Push,
    // fstp/fistp to memory: store ST0 (with conversion), then pop.
    PopStore,
    // fstp %st(i): store ST0 into slot i, then pop.
    PopSlot,
    // fst %st(i): store ST0 into slot i without popping.
    StoreSlot,
    // faddp/fsubp/fmulp/fdivp/fsubrp/fdivrp on st(1).
    PopArith,
    // Same with an explicit st(i) slot (i>=2).
    PopArithSlot,
    // fadd/fsub/fmul/fdiv/fsubr/fdivr between ST0 and st(i).
    RegArith,
    // Same between ST0 and a memory operand.
    MemArith,
    // fsqrt/fabs/fchs.
    Unary,
    // fcomi/fcomip/fucomi/fucomip: compare ST0 with st(i) into EFLAGS.
    Compare,
    // fxch %st(i): swap ST0 and st(i).
    Fxch,
    // fcmovcc %st(0), %st(i): conditional move st(i) into ST0.
    CondMove,
  };

  struct X87WindowSpec {
    size_t Start = 0;
    size_t End = 0;
    X87WindowKind Kind = X87WindowKind::Library;

    // Library intrinsics (environment instructions, fprem).
    std::string IntrinsicName;
    std::vector<VarnodeView> Args;
    std::vector<llvm::Type *> ArgTypes;
    llvm::Type *ResultType = nullptr;
    // fnstsw/fnstcw: write the returned word to a register (AX) or memory.
    std::optional<VarnodeView> ResultRegister;
    // fldenv: the library reads the FPU environment image from the pointer
    // argument itself, so the group's memory LOADs must not be lowered.
    bool SuppressLoads = false;
    // fstenv/fldenv: the intrinsic takes a memory pointer and touches normal
    // memory, unlike the register-value intrinsics.
    bool AccessesMemory = false;
    // fprem: the library call result becomes the new ST0.
    bool StoreResultToST0 = false;

    // fcomi/fucomip: write EFLAGS CF/PF/ZF from the comparison and clear
    // AF/SF/OF; the FPU status word stays library-internal.
    bool WritesComparisonFlags = false;
    // fucomi/fucomip vs fcomi/fcomip.  Both set the same flags (PF on
    // unordered, ZF/CF include the unordered case), matching the x86.sinc
    // fcomi macro; the difference is only the invalid-operation exception.
    bool Unordered = false;

    // st(i) slot operand for Push(fld %st(i))/PopSlot/StoreSlot/PopArithSlot/
    // RegArith/Compare/Fxch.
    uint32_t SlotIndex = 0;
    // fstp/fistp memory store target.
    std::optional<VarnodeView> StoreAddress;
    std::optional<uint32_t> StoreValueSize;
    // fild/fistp integer conversion.
    bool IsInt = false;
    // Memory operand for Push/MemArith: the raw LOAD result varnode.
    std::optional<VarnodeView> MemValue;
    llvm::Type *MemValueType = nullptr;
    // fldz/fld1 constant.
    llvm::ConstantFP *PushConstant = nullptr;
    // faddp-family binary opcode (FloatAdd/FloatSub/FloatMult/FloatDiv).
    PcodeOpcode ArithOpcode = PcodeOpcode::FloatAdd;
    // Whether the p-code arithmetic op has ST0 as input0; the other input is
    // the st(i) slot or the memory operand.  The p-code operand order is the
    // semantic operand order (e.g. FSUBP is FLOAT_SUB(ST1, ST0), FSUBRP is
    // FLOAT_SUB(ST0, ST1)), so no separate reverse flag is needed.
    bool ST0IsInput0 = true;
    // Unary kind for Unary.
    enum class UnaryKind { Sqrt, Abs, Chs } Unary = UnaryKind::Sqrt;
    // fcomip/fucomip/fstp: pop after the operation.
    bool Pops = false;
    // fcmovcc condition (CondMove only), naming the EFLAGS condition the
    // move tests: B/E/BE/U test CF/ZF/PF positively, NB/NE/NBE/NU negate.
    enum class CondMoveKind { B, E, BE, U, NB, NE, NBE, NU } CondMove =
        CondMoveKind::B;
  };

  struct X86CallStackSpec {
    const char *ArchName = "";
    const char *StackPointerRegister = "";
    uint32_t PointerSize = 0;
  };

  struct RegisterRead {
    llvm::Value *Value = nullptr;
    RegisterAccess Access;
  };

std::string varnodeKey(const VarnodeView &varnode);

std::string valueName(const VarnodeView &varnode);

unsigned bitWidth(uint32_t byteSize);

std::optional<uint32_t>
inferPointerByteSizeFromRegisters(const std::vector<RegisterInfo> &registers);

void setModuleDataLayoutFromPointerSize(llvm::Module &module,
                                        uint32_t pointerByteSize,
                                        bool isBigEndian);

bool isX87StackVarnode(const VarnodeView &varnode);

uint32_t x87StackIndex(const VarnodeView &varnode);

bool isFpuEnvVarnode(const VarnodeView &varnode);

bool touchesX87Stack(const PcodeProgram &program, size_t start, size_t end);

std::vector<RegisterInfo>
x87WindowRegisters(const std::vector<RegisterInfo> &registers);

VarnodeView x87StackVarnode(const std::vector<RegisterInfo> &registers,
                            uint32_t index);

bool isFloatBinaryOpcode(PcodeOpcode opcode);

bool isSseFloatWriteMnemonic(llvm::StringRef mnemonic);

std::string fpSuffix(llvm::Type *type);

std::string popArithName(PcodeOpcode opcode, const VarnodeView &input0);

std::string memArithName(PcodeOpcode opcode, bool memIsInput0);

std::string regArithName(PcodeOpcode opcode, const VarnodeView &input0);

class PcodeLowerer {
public:
  PcodeLowerer(llvm::LLVMContext &context, llvm::Module &module, llvm::Function &function, llvm::IRBuilder<> &builder, const PcodeLoweringConfig &config);
  bool lower(const PcodeProgram &program, std::string &errorMessage);

  void narrowMaskedRegisterReads();

  // x86-64 的 32 位 GPR 写会清零高 32 位。Sleigh 把这件事展开成第二条 p-code
  // （RAX = INT_ZEXT(EAX)），落到 IR 就是 `store i64 (zext i32 v), @RAX`。
  // 这里把它改写成两条显式的部分写：
  //     partial_write.i32(@RAX, v, 0)     ; [0:32) = v
  //     partial_write.i32(@RAX, 0, 32)    ; [32:64) = 0
  // 清零因此成为一条独立的状态写，而不是一条把值变宽的数据流；后续按位段拆分
  // 32 位写时不再需要绕开 zext / 整存。
  void expandZeroExtensionRegisterWrites();

  bool usesNativeCfg() const;

  std::vector<std::pair<uint64_t, uint64_t>> sortedNativeRanges() const;

  bool nativeRangesCoverAddress(uint64_t address) const;

  std::optional<std::pair<uint64_t, uint64_t>>
  nativeRangeForAddress(uint64_t address) const;

  llvm::BasicBlock *entryBlockForProgram(std::string &errorMessage);

  static bool isTerminator(PcodeOpcode opcode);

  static bool sameVarnode(const VarnodeView &lhs, const VarnodeView &rhs);

  static bool isConstValue(const VarnodeView &varnode, uint64_t value,
                           uint32_t size);

  static bool isRegisterNamed(const VarnodeView &varnode,
                              const char *registerName, uint32_t size);

  static std::optional<X86CallStackSpec>
  x86CallStackSpec(const PcodeProgram &program);

  static bool isX86StackPointer(const VarnodeView &varnode,
                                const X86CallStackSpec &spec);

  static bool isX86StackPointerAdjust(const PcodeOpView &op,
                                      PcodeOpcode opcode,
                                      const X86CallStackSpec &spec);

  static bool isX86ReturnAddressStore(const PcodeOpView &op,
                                      const VarnodeView &stackPointer,
                                      uint64_t fallthrough,
                                      const X86CallStackSpec &spec);

  static bool isX86ReturnAddressLoad(const PcodeOpView &op,
                                     const VarnodeView &returnTarget,
                                     const X86CallStackSpec &spec);

  bool suppressX86CallStackEffect(size_t start, size_t end,
                                  const X86CallStackSpec &spec);

  bool suppressX86ReturnStackEffect(size_t start, size_t end,
                                    const X86CallStackSpec &spec);

  void warnX86StackPatternMiss(uint64_t address, const char *kind,
                               const X86CallStackSpec &spec);

  void prepareX86CallReturnStackSuppression(const PcodeProgram &program);

  void suppressAArch64LinkRegisterEffects(size_t start, size_t end,
                                          bool hasCall, bool hasReturn);

  void prepareX86PcThunkSuppression(const PcodeProgram &program);

  static const PcodeOpView *findProducer(const PcodeProgram &program,
                                         size_t start, size_t end,
                                         const VarnodeView &target);

  std::optional<X87WindowSpec>
  classifyX87Intrinsic(const PcodeProgram &program, size_t start,
                       size_t end);

  void prepareSseFloatWriteMarkers(const PcodeProgram &program);

  void prepareX87Window(const PcodeProgram &program);

  static const PcodeOpView *
  findStackWrite(const PcodeProgram &program, size_t start, size_t end,
                 PcodeOpcode opcode, int outputIndex);

  static std::optional<uint32_t>
  stIndexFromSt0Copy(const PcodeProgram &program, size_t start, size_t end);

  static std::optional<uint32_t>
  stIndexFromSt0WriteCopy(const PcodeProgram &program, size_t start,
                          size_t end);

  static VarnodeView stIndexVarnode(uint32_t index);

  std::optional<X87WindowSpec>
  classifyX87ByMnemonic(const PcodeProgram &program, size_t start,
                        size_t end, const std::string &mnemonic);

  std::optional<X87WindowSpec>
  classifyX87ByShape(const PcodeProgram &program, size_t start, size_t end);

  llvm::Value *toIntrinsicArg(llvm::Value *value, llvm::Type *targetType);

  llvm::Type *x87Fp80();

  llvm::Value *readX87ST(uint32_t index, bool windowShift = false);

  void writeX87ST(uint32_t index, llvm::Value *value);

  void x87WindowPush(llvm::Value *value);

  void x87WindowPop();

  void x87PopIntoST1();

  llvm::Value *x87Peek(uint32_t index);

  void x87Poke(uint32_t index, llvm::Value *value);

  llvm::Value *readX87Slot(uint32_t index);

  llvm::Value *x87FloatArith(PcodeOpcode opcode, llvm::Value *lhs,
                             llvm::Value *rhs);

  bool lowerX87Library(const X87WindowSpec &spec, std::string &errorMessage);

  bool lowerX87Push(const X87WindowSpec &spec, std::string &errorMessage);

  bool lowerX87PopStore(const X87WindowSpec &spec,
                        std::string &errorMessage);

  bool lowerX87PopSlot(const X87WindowSpec &spec, std::string &errorMessage);

  bool lowerX87StoreSlot(const X87WindowSpec &spec,
                         std::string &errorMessage);

  bool lowerX87PopArith(const X87WindowSpec &spec,
                        std::string &errorMessage);

  bool lowerX87RegArith(const X87WindowSpec &spec,
                        std::string &errorMessage);

  bool lowerX87MemArith(const X87WindowSpec &spec,
                        std::string &errorMessage);

  bool lowerX87Unary(const X87WindowSpec &spec, std::string &errorMessage);

  bool lowerX87Compare(const X87WindowSpec &spec,
                       std::string &errorMessage);

  bool lowerX87Fxch(const X87WindowSpec &spec, std::string &errorMessage);

  bool lowerX87CondMove(const X87WindowSpec &spec,
                        std::string &errorMessage);

  std::optional<int> x87BlockDepthDelta(size_t blockIndex) const;

  bool computeX87BlockDepths(const PcodeProgram &program,
                             llvm::BasicBlock &blockForEntry);

  bool lowerX87Window(const X87WindowSpec &spec, std::string &errorMessage);

  std::string blockName(uint64_t address);

  std::string addressFunctionName(uint64_t address);

  std::optional<uint64_t> directTarget(const PcodeOpView &op,
                                       size_t inputIndex);

  std::optional<size_t> relativeTargetIndex(size_t opIndex,
                                            const PcodeOpView &op,
                                            size_t inputIndex,
                                            size_t opCount);

  int64_t relativeBranchOffset(const VarnodeView &target);

  void addBlockStart(std::set<size_t> &starts,
                     const std::map<uint64_t, size_t> &firstOpForAddress,
                     uint64_t address);

  void addNativeBlockStart(std::set<size_t> &starts, size_t start,
                           uint64_t blockAddress, uint64_t blockEnd,
                           bool internalPcodeBlock = false);

  bool buildBasicBlocks(const PcodeProgram &program,
                        std::string &errorMessage);

  std::optional<size_t> blockEndForStart(const PcodeProgram &program,
                                         size_t blockIndex,
                                         std::string &errorMessage);

  uint64_t blockAddressForStart(size_t start) const;

  uint64_t blockAddressForIndex(size_t blockIndex) const;

  uint64_t parentBlockAddressForIndex(size_t blockIndex) const;

  const std::vector<uint64_t> *
  nativeSuccessorsForBlockIndex(size_t blockIndex,
                                uint64_t &factBlockAddress) const;

  bool isInternalPcodeBlock(size_t blockIndex) const;

  llvm::BasicBlock *nextBlock(size_t blockIndex);

  llvm::BasicBlock *internalPcodeContinuation(size_t blockIndex,
                                              size_t opIndex);

  bool nativeFallthroughBlock(size_t blockIndex, llvm::BasicBlock *&result,
                              std::string &errorMessage);

  bool nativeConditionalFalseBlock(size_t blockIndex, uint64_t trueTarget,
                                   llvm::BasicBlock *fallback,
                                   llvm::BasicBlock *&result,
                                   std::string &errorMessage);

  bool nativeEmptyBlockSuccessor(uint64_t blockAddress,
                                 llvm::BasicBlock *&result,
                                 std::string &errorMessage);

  bool nativeIndirectBranchSuccessor(
      size_t blockIndex,
      std::vector<std::pair<uint64_t, llvm::BasicBlock *>> &result,
      std::string &errorMessage);

  llvm::BasicBlock *blockForTarget(uint64_t address);

  llvm::BasicBlock *blockForNativeTarget(uint64_t address,
                                         std::string &errorMessage);

  // SLEIGH 把 CMOV 一类指令的内部跳转目标写成“指令结束地址”。如果该地址
  // 后面到块尾的字节不再产生任何 p-code（典型是 nopl 填充），discovery 注册
  // 不出内部块，lowering 会误报 missing native block。这里把这类目标归一到
  // 当前 native block 唯一的块尾后继，语义就是“继续执行下一条指令”。
  std::optional<uint64_t> resolveOrphanBranchTarget(size_t opIndex,
                                                    uint64_t target) const;

  bool isInternalPcodeTarget(size_t blockIndex, llvm::BasicBlock *targetBlock);

  bool nativeDirectBranchTarget(size_t blockIndex, uint64_t target,
                                llvm::BasicBlock *targetBlock,
                                std::string &errorMessage);

  bool nativeConditionalTrueTarget(size_t blockIndex, uint64_t target,
                                   llvm::BasicBlock *targetBlock,
                                   std::string &errorMessage);

  llvm::BasicBlock *
  tailJumpBlockForKnownFunction(uint64_t address,
                                const std::string &calleeName);

  llvm::BasicBlock *blockForRelativeTarget(size_t opIndex,
                                           const PcodeOpView &op,
                                           size_t inputIndex,
                                           std::string &errorMessage);

  llvm::BasicBlock *exitBlock();

  llvm::BasicBlock *nativeIndirectSwitchDefaultBlock(uint64_t blockAddress);

  llvm::Value *asCondition(llvm::Value *value);

  bool lowerTerminator(size_t blockIndex, size_t opIndex, const PcodeOpView &op,
                       llvm::BasicBlock *fallthrough,
                       std::string &errorMessage);

  llvm::Type *intType(uint32_t byteSize);

  llvm::Type *floatType(uint32_t byteSize);

  uint32_t floatByteSize(llvm::Type *type) const;

  llvm::Value *readFloatBits(const VarnodeView &varnode, llvm::Type *floatTy);

  void writeFloatBits(const VarnodeView &varnode, llvm::Value *value);

  llvm::Value *resize(llvm::Value *value, uint32_t byteSize);

  uint32_t pointerByteSize() const;

  llvm::Value *read(const VarnodeView &varnode);

  // 指令内 p-code 循环（如 x86 bsr/bsf 的 <start> 回边）里跨内部基本块读写
  // 的 unique 槽位物化为函数入口 alloca，lowering 结束后由 PromoteMemToReg
  // 提成 phi。线性 SSA 缓存看不到回边定义（循环头先于回边体生成），会把
  // 循环头读到的计数器烤成初始常量。见 prepareMaterializedUniques。
  struct MaterializedUniqueSlot {
    uint64_t Offset = 0;
    uint32_t Size = 0;
    llvm::AllocaInst *Alloca = nullptr;
  };

  void prepareMaterializedUniques(const PcodeProgram &program);
  const MaterializedUniqueSlot *
  findMaterializedUniqueSlot(const VarnodeView &varnode) const;
  llvm::Value *readMaterializedUnique(const VarnodeView &varnode,
                                      const MaterializedUniqueSlot &slot);
  void writeMaterializedUnique(const VarnodeView &varnode, llvm::Value *value,
                               const MaterializedUniqueSlot &slot);

  // x86 BSR/BSF 指令组：Sleigh 把零输入处理成写 bitIndex 初值并把 bitIndex
  // 无条件写回目的寄存器（src == 0 时变成 63/31/15 或 0），与实机硬件在
  // src == 0 时保留目的寄存器原值不一致。prepareBitScanGroups 按指令助记符
  // 和指令内 p-code 形态识别整组，lowerBitScan 直接把整条指令 lower 成
  // ctlz/cttz + select + ZF = (src == 0)。
  struct BitScanGroupSpec {
    size_t Start = 0;
    size_t End = 0;
    size_t FirstTerminator = 0;
    size_t DoneIndex = 0;
    bool IsBsf = false;
    VarnodeView Source;
    VarnodeView Destination;
    // 目的寄存器所在的最大覆盖寄存器（x86-64 下 32/16 位写对应 RAX/RSI 等
    // 64 位寄存器），读写都用它，保证 src == 0 时高 32 位不被清零。
    VarnodeView DestinationReg;
    VarnodeView ZeroFlag;
    std::vector<size_t> SourceOps;
  };

  void prepareBitScanGroups(const PcodeProgram &program);
  const BitScanGroupSpec *bitScanGroupForOp(size_t opIndex) const;
  bool lowerBitScan(const BitScanGroupSpec &spec, std::string &errorMessage);

  // 换块时丢弃寄存器读缓存和"按位区间的寄存器值"表：两者都只有块内作用域
  // （寄存器写 / 调用 / 换块都会让它们失效）。
  void syncRegisterCacheBlock();

  std::optional<uint64_t> sourceRam(const VarnodeView &varnode) const;

  llvm::Function *getOrInsertVoidFunction(const std::string &name);

  llvm::GlobalVariable *externalDataGlobal(const std::string &name,
                                           llvm::Type *type);

  ConstantAddressOrigin currentConstantOrigin() const;

  void setSourceRam(const VarnodeView &varnode, std::optional<uint64_t> source);

  void write(const VarnodeView &varnode, llvm::Value *value);

  llvm::Value *visibleCachedValue(const VarnodeView &varnode,
                                  llvm::Value *value);

  void cacheValue(const VarnodeView &varnode, llvm::Value *value);

  llvm::Value *lookupCachedValue(const VarnodeView &varnode);

  void clearCachedValues();

  void replaceCachedValue(llvm::Value *oldValue, llvm::Value *newValue);

  bool instructionDefBlockIsDirectPred(llvm::Instruction &instruction,
                                       llvm::BasicBlock &block);

  bool instructionDominatesBlock(llvm::Instruction &instruction,
                                 llvm::BasicBlock &block);

  llvm::Value *unknownValueAtEnd(llvm::BasicBlock &block, llvm::Type *type,
                                 llvm::Twine name);

  bool requireInputCount(const PcodeOpView &op, size_t count,
                         std::string &errorMessage);

  bool lowerBinary(const PcodeOpView &op, std::string &errorMessage);

  bool lowerCompare(const PcodeOpView &op, std::string &errorMessage);

  bool lowerCast(const PcodeOpView &op, std::string &errorMessage);

  bool lowerUnary(const PcodeOpView &op, std::string &errorMessage);

  bool lowerSubpiece(const PcodeOpView &op, std::string &errorMessage);

  bool lowerPiece(const PcodeOpView &op, std::string &errorMessage);

  bool lowerCountBits(const PcodeOpView &op, std::string &errorMessage);

  bool lowerCopyLike(const PcodeOpView &op, std::string &errorMessage);

  bool lowerPtrAdd(const PcodeOpView &op, std::string &errorMessage);

  bool lowerPtrSub(const PcodeOpView &op, std::string &errorMessage);

  bool lowerSignedBorrow(const PcodeOpView &op, std::string &errorMessage);

  bool lowerAddOverflow(const PcodeOpView &op, std::string &errorMessage);

  bool lowerBoolNegate(const PcodeOpView &op, std::string &errorMessage);

  bool lowerBoolBinary(const PcodeOpView &op, std::string &errorMessage);

  bool lowerFloatBinary(const PcodeOpView &op, std::string &errorMessage);

  bool lowerFloatCompare(const PcodeOpView &op, std::string &errorMessage);

  bool lowerFloatNan(const PcodeOpView &op, std::string &errorMessage);

  bool lowerFloatUnary(const PcodeOpView &op, std::string &errorMessage);

  bool lowerFloatCast(const PcodeOpView &op, std::string &errorMessage);

  llvm::GlobalVariable *memoryGlobal();

  llvm::Value *memoryPointer(llvm::Value *address);

  bool requireConstSpaceSelector(const PcodeOpView &op,
                                 std::string &errorMessage);

  bool lowerLoad(const PcodeOpView &op, std::string &errorMessage);

  bool lowerStore(const PcodeOpView &op, std::string &errorMessage);

  bool lowerHelperCall(const PcodeOpView &op, std::string &errorMessage);

  llvm::CallInst *lowerKnownVoidCall(const std::string &calleeName);

  llvm::CallInst *createUnknownVoidIndirectCall(const VarnodeView &target);

  bool lowerUnknownVoidIndirectCall(const VarnodeView &target);

  bool lowerUnknownVoidIndirectTailJump(const VarnodeView &target);

  bool lowerKnownVoidTailJump(const std::string &calleeName);

  bool lowerCall(const PcodeOpView &op, std::string &errorMessage);

  bool lowerCallInd(const PcodeOpView &op, std::string &errorMessage);

  bool lowerX86Movmskpd(const PcodeOpView &op, std::string &errorMessage);

  std::string userOpName(uint64_t index) const;

  bool isUserOp(const PcodeOpView &op, llvm::StringRef name,
                uint64_t index) const;

  bool lowerUnknownUserOp(const PcodeOpView &op, std::string &errorMessage);

  void warnUnsupportedUserOp(uint64_t index, const std::string &name,
                             uint64_t address, const std::string &helperName);

  bool lowerCallOther(const PcodeOpView &op, std::string &errorMessage);

  bool lowerOp(const PcodeOpView &op, std::string &errorMessage);

private:
  llvm::LLVMContext &Context;
  llvm::Module &Module;
  llvm::Function &Function;
  llvm::IRBuilder<> &Builder;
  const PcodeLoweringConfig &Config;
  std::unordered_map<std::string, llvm::Value *> Values;
  // 同一函数里指令内多基本块（如 AArch64 csel）对同一 unique 临时量在
  // 不同块各有定义；按块记录定义，供 visibleCachedValue 在汇合块查最近
  // 支配前驱的定义并构造 join PHI。
  std::map<std::string, std::map<llvm::BasicBlock *, llvm::Value *>>
      ValuesByBlock;
  // unique-space ranges cached in Values, so a later read of a sub-slice of a
  // cached unique temporary can be extracted from the whole value, and a
  // write overlapping a cached range invalidates the stale entry.
  struct UniqueCachedRange {
    uint64_t Offset = 0;
    uint32_t Size = 0;
    llvm::Value *Value = nullptr;
  };
  std::vector<UniqueCachedRange> UniqueRanges;
  // prepareMaterializedUniques 选出的指令内循环 unique 区间（已合并重叠
  // 区间），Offset 为区间起始 unique offset，Size 为区间字节宽。
  std::vector<MaterializedUniqueSlot> MaterializedUniqueSlots;
  std::map<std::pair<std::string, llvm::BasicBlock *>, llvm::Value *>
      NonDominatingReadValues;
  // 同一段 p-code 里同一寄存器位段只发射一次读。SLEIGH 的比较类指令经常把同一个
  // varnode 读两次（`pcmpeqd %xmm0,%xmm0`、`cmp %eax,%eax` 这类自比较 idiom），
  // 两次 partial_read 会让寄存器 summary 把"自比较"当成入口依赖（hexx64 的 385 个
  // ZMM0 返回槽就是这么来的，见 logs/20261119-02）。寄存器写、调用、换块时失效。
  // 只缓存寄存器读；ram 的 load 不缓存（可能被未知 store 别名）。
  std::map<std::string, llvm::Value *> RegisterReadCache;
  llvm::BasicBlock *RegisterReadCacheBlock = nullptr;

  std::unordered_map<std::string, uint64_t> SourceRamByVarnode;
  std::vector<size_t> BlockStarts;
  std::vector<size_t> BlockEnds;
  // 当前正在 lower 的 native block 地址，只用于把 CFG 失败定位到来源块。
  std::optional<uint64_t> CurrentNativeBlockAddress;
  std::unordered_map<size_t, uint64_t> NativeBlockAddressForStart;
  std::unordered_map<size_t, uint64_t> NativeParentBlockAddressForStart;
  std::unordered_map<size_t, uint64_t> NativeBlockEndForStart;
  std::set<size_t> NativeInternalPcodeStarts;
  std::unordered_map<size_t, llvm::BasicBlock *> BlockForStart;
  std::unordered_map<uint64_t, llvm::BasicBlock *> BlockForAddress;
  std::unordered_map<uint64_t, llvm::BasicBlock *> TailJumpBlockForAddress;
  std::set<size_t> SuppressedPcodeOpIndices;
  std::set<size_t> FloatWriteOpIndices;
  bool CurrentOpIsFloatWrite = false;
  const PcodeOpView *CurrentOp = nullptr;
  // i386 get_pc_thunk fold: varnodeKey(reg) -> PIC base value, valid
  // only within the current block until a register write/call.
  std::unordered_map<std::string, uint64_t> PicBaseByVarnode;
  std::unordered_map<std::string, llvm::GlobalVariable *>
      ExternalDataGlobals;
  std::map<size_t, std::pair<VarnodeView, uint64_t>> ThunkBaseWrites;
  std::map<size_t, X87WindowSpec> X87Groups;
  std::map<size_t, BitScanGroupSpec> BitScanGroups;
  VarnodeView StVarnodes[2];
  std::vector<uint64_t> EmptyNativeBlockAddresses;
  std::vector<llvm::BasicBlock *> ExternalTargetBlocks;
  const std::vector<PcodeOpView> *CurrentProgramOps = nullptr;
  const PcodeProgram *CurrentProgram = nullptr;
  std::map<size_t, unsigned> X87BlockEntryDepth;  // blockStarts 下标 -> 入口深度
  bool PreciseX87Depth = false;
  std::optional<unsigned> X87Depth;  // 当前位置的深度；nullopt = 退回旧模型
  llvm::BasicBlock *ExitBlock = nullptr;
  llvm::GlobalVariable *Memory = nullptr;
  std::unique_ptr<RegisterStorage> Registers;
  std::vector<RegisterRead> RegisterReads;
  uint64_t MaskedRegisterReadsNarrowed = 0;
  uint64_t ZeroExtensionWritesExpanded = 0;
};

} // namespace notdec::bin2llvm
