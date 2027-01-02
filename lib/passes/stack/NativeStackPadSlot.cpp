#include "notdec-bin2llvm/passes/stack/NativeStackPadSlot.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"

#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"
#include "notdec-bin2llvm/core/NativePipelineSpec.h"
#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"
#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"
#include "notdec-bin2llvm/passes/vararg/NativeVarArgRewrite.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Local.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {

namespace {

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

bool isRegisterGlobal(const llvm::Value *value) {
  return nativeRegisterGlobalFromPointer(value) != nullptr;
}

std::string registerNameOf(const llvm::Value *value) {
  if (value == nullptr) {
    return std::string();
  }
  if (const llvm::GlobalVariable *global =
          nativeRegisterGlobalFromPointer(value)) {
    return nativeRegisterName(*global);
  }
  const auto *global =
      llvm::dyn_cast<llvm::GlobalVariable>(value->stripPointerCasts());
  if (global == nullptr) {
    return std::string();
  }
  return global->getName().str();
}

// 溢出安全的定长 store 字节数/位数：unsized 或 scalable 类型返回 nullopt，
// 调用方必须按保守拒绝处理（绝不能对这些类型调用 getFixedValue()）。
static std::optional<uint64_t> fixedStoreBytes(const llvm::DataLayout &layout,
                                               llvm::Type *type) {
  if (type == nullptr || !type->isSized()) {
    return std::nullopt;
  }
  llvm::TypeSize size = layout.getTypeStoreSize(type);
  if (size.isScalable()) {
    return std::nullopt;
  }
  return size.getFixedValue();
}

static std::optional<uint64_t> fixedStoreBits(const llvm::DataLayout &layout,
                                              llvm::Type *type) {
  std::optional<uint64_t> bytes = fixedStoreBytes(layout, type);
  if (!bytes ||
      *bytes > std::numeric_limits<uint64_t>::max() / 8) {
    return std::nullopt;
  }
  return *bytes * 8;
}

// NativeStackAddress 没有序，用 (Kind, Base, Offset) 当 std::map 的键。
using SlotKey = std::tuple<int, const void *, int64_t>;

SlotKey slotKey(const NativeStackAddress &address) {
  return SlotKey(static_cast<int>(address.Kind), address.Base, address.Offset);
}

NativeStackAddress addressFromKey(const SlotKey &key) {
  NativeStackAddress address;
  address.Kind = static_cast<NativeStackAddressKind>(std::get<0>(key));
  address.Base = const_cast<llvm::Value *>(
      static_cast<const llvm::Value *>(std::get<1>(key)));
  address.Offset = std::get<2>(key);
  return address;
}

bool addressInRange(const NativeStackAddress &address,
                    const NativeStackAddress &low,
                    const NativeStackAddress &high) {
  if (address.Kind != low.Kind || address.Base != low.Base) {
    return false;
  }
  return address.Offset >= low.Offset && address.Offset < high.Offset;
}

std::optional<NativeStackAddress>
slotOf(llvm::Value *pointer, const NativeStackAddressAnalysis &addresses) {
  return addresses.addressForPointer(pointer);
}

bool addressIsCurrentStackPointer(const NativeStackAddress &address,
                                  const std::optional<NativeStackAddress> &sp) {
  return sp.has_value() && *sp == address;
}

// 一个 push/pop 形态的访问：地址正好是此刻的 SP。
struct SlotAccess {
  NativeStackAddress Address;
  SlotKey Key;
};

std::optional<SlotAccess>
slotAccessAtStackTop(const llvm::Instruction &inst, llvm::Value *pointer,
                     const NativeStackAddressAnalysis &addresses) {
  std::optional<NativeStackAddress> address = slotOf(pointer, addresses);
  if (!address) {
    return std::nullopt;
  }
  if (!addressIsCurrentStackPointer(*address, addresses.stackPointerBefore(inst))) {
    return std::nullopt;
  }
  return SlotAccess{*address, slotKey(*address)};
}

// 寄存器是否被 ABI 归为 callee-saved（effect = unaffected）。
std::set<std::string> calleeSavedRegisters(const NativeAbiSpec &abi) {
  std::set<std::string> result;
  for (const NativeAbiEffect &effect : abi.Effects) {
    if (effect.Kind != NativeAbiEffectKind::Unaffected) {
      continue;
    }
    if (effect.Storage.Kind != NativeAbiStorageKind::Register) {
      continue;
    }
    if (!effect.Storage.Name.empty()) {
      result.insert(effect.Storage.Name);
    }
  }
  return result;
}

// ---------------------------------------------------------------------------
// callee 的栈实参范围 D
// ---------------------------------------------------------------------------

struct CalleeStackInfo {
  // Known=false 表示 D 不可靠（外部函数、变参、栈地址逃逸、帧指针读不完整）。
  bool Known = false;
  uint64_t Bytes = 0;
  bool Variadic = false;
  bool Escaped = false;
  // 所有可达 ReturnInst 处 SP 都回到 EntryStackPointer + 0，且至少有一条
  // ReturnInst。栈不平衡的 callee 不能当作零栈参调用跨过。
  bool StackBalanced = false;
  // 帧指针折叠之后仍有无法解析且可能进入栈实参区的访存，D 只是一部分。
  bool Incomplete = false;
  // Known && !Variadic && !Escaped && !Incomplete：静态读集已经证明是精确上界。
  bool ExactUpperBound = false;
  // 零栈偏移的纯尾调用目标：(callee, 尾跳点的 SP 相对 entry_sp 的偏移)。
  // 本函数没有调整栈帧时，callee 读的栈实参就是本函数读的栈实参，
  // 所以 D 要取两者的并集。
  std::vector<std::pair<const llvm::Function *, int64_t>> TailTargets;
};

// ---------------------------------------------------------------------------
// 调用点语义提示的精确栈实参字节数 D
//
// 匹配语义由公共 findNativeCallsiteHint 统一。优先用提示里钉死的
// `stack_arg_bytes`；否则在已知 VarArg 外部原型时由
// vararg_int_args/vararg_float_args 按 SysV x86-64 ABI 推导——前 6 个
// GP 与前 8 个 XMM 实参走寄存器，其余落栈：
//   stack_args = max(0, fixedGP + varargInt - 6)
//              + max(0, fixedXMM + varargFloat - 8),  D = stack_args * 8
// 缺省一侧的变参个数按 0 计；两侧都缺省则不推导。有类型表的原型逐项
// 分类（非 Float/Double/I32/I64/PointerSized/I8 直接放弃）；无类型表时按
// 默认表惯例把固定实参记为 GP（printf 家族的固定参均为 GP）。无论哪条
// 路径，调用方都还要做 D % 16 == 8 且 D == -currentDelta - 8 的精确
// 布局等式校验，不匹配即保守拒绝。
// ---------------------------------------------------------------------------

const NativeExternalPrototype *
lookupPadExternalPrototype(const NativeStackPadSlotOptions &options,
                           llvm::StringRef name) {
  if (const NativeExternalPrototype *proto =
          lookupNativeExternalPrototype(options.ExternalPrototypes, name)) {
    return proto;
  }
  return lookupNativeExternalPrototype(defaultNativeExternalPrototypes(),
                                       name);
}

std::optional<uint64_t>
hintedCallsiteStackBytes(const llvm::CallBase &call,
                         const NativeStackPadSlotOptions &options) {
  if (options.CallsiteHints.empty()) {
    return std::nullopt;
  }
  const NativeCallsiteHint *hint =
      findNativeCallsiteHint(call, options.CallsiteHints);
  if (hint == nullptr) {
    return std::nullopt;
  }
  if (hint->StackArgBytes) {
    if (*hint->StackArgBytes % 8 != 0) {
      return std::nullopt;
    }
    return hint->StackArgBytes;
  }
  if (!hint->VarArgIntArgs && !hint->VarArgFloatArgs) {
    return std::nullopt;
  }
  const llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr) {
    return std::nullopt;
  }
  const NativeExternalPrototype *proto =
      lookupPadExternalPrototype(options, callee->getName());
  if (proto == nullptr || !proto->VarArg || !proto->ParamSlots.empty()) {
    return std::nullopt;
  }
  if (!proto->CallingConvention.empty() &&
      proto->CallingConvention != "sysv" &&
      proto->CallingConvention != "cdecl") {
    return std::nullopt;
  }
  __int128 fixedGP = 0;
  __int128 fixedXMM = 0;
  if (!proto->TypedParams.empty()) {
    if (proto->TypedParams.size() != proto->FixedArgs) {
      return std::nullopt;
    }
    for (const NativeExternalPrototype::ValueType type :
         proto->TypedParams) {
      switch (type) {
      case NativeExternalPrototype::ValueType::Float:
      case NativeExternalPrototype::ValueType::Double:
        ++fixedXMM;
        break;
      case NativeExternalPrototype::ValueType::I32:
      case NativeExternalPrototype::ValueType::I64:
      case NativeExternalPrototype::ValueType::PointerSized:
      case NativeExternalPrototype::ValueType::I8:
        ++fixedGP;
        break;
      default:
        return std::nullopt;
      }
    }
  } else {
    fixedGP = proto->FixedArgs;
  }
  const __int128 varArgInt =
      hint->VarArgIntArgs ? static_cast<__int128>(*hint->VarArgIntArgs) : 0;
  const __int128 varArgFloat = hint->VarArgFloatArgs
                                   ? static_cast<__int128>(*hint->VarArgFloatArgs)
                                   : 0;
  const __int128 gpOverflow = fixedGP + varArgInt > 6
                                  ? fixedGP + varArgInt - 6
                                  : 0;
  const __int128 xmmOverflow = fixedXMM + varArgFloat > 8
                                   ? fixedXMM + varArgFloat - 8
                                   : 0;
  const __int128 stackArgs = gpOverflow + xmmOverflow;
  if (stackArgs < 0 || stackArgs > static_cast<__int128>(1) << 60) {
    return std::nullopt;
  }
  return static_cast<uint64_t>(stackArgs * 8);
}

// ---------------------------------------------------------------------------
// 模块级只读 CalleeClobberInfo 摘要（8 个 caller-saved GP 寄存器）
//
// 对每个有函数体的内部函数 G，按寄存器计算三组 8-bit 掩码：
//   Preserves         —— G 既不写该寄存器，也不调用任何未保留它的非 helper
//                        调用（外调/间接调/未保留内部调都会清零该位）；
//   MustExternalClobber —— 从 G 的所有 ReturnInst 反向可达的每条路径都停在
//                        会 clobber 该寄存器的调用上（标准外部调用，或已知
//                        MustExternalClobber 的内部调用），沿途无语义写、
//                        不到达入口（仅用于 __stack_chk_fail 校验的 canary
//                        写被忽略）；
//   MayExternalClobber  —— 存在至少一条这样的反向路径停在 clobber 调用上
//                        （标准外部调用或 May/MustExternalClobber 的内部
//                        调用）。
// Must/May 用底向上单调不动点从全 0 开始递增，最多 16 轮；提前停只会少标，
// 不会误标。Preserves 则用调用图反向可达精确计算：一个函数保留 R 当且仅
// 当它本地不写 R、不做外调/间接调，且所有内部被调函数都保留 R。
// MustOverwriteBeforeRead —— 9 个 GP 寄存器（含 RAX）的前向摘要：从入口
// 出发每条路径都在第一次读 R 之前先全宽覆写 R（本地 store/partial_write
// 拼齐、已知 MustOverwrite 的内部调用、或不读 R 的标准外部调用）。同样用
// 底向上单调不动点从全 0 开始递增，嵌套内部调用只消费已经证实的位。
// NoReadBeforeOverwrite —— 9 个 GP 寄存器（含 RAX）的跨函数安全摘要：
// 从入口沿每条可达路径在读到 R 之前要么已全宽覆写/被不读 R 的外部或
// MustOverwrite 内部调用截断，要么早退到 ret/unreachable（允许未覆写直接
// 返回）。最大不动点从所有已定义函数开始单调收缩，调用点侧仅用于穿透
// 内部调用继续验证调用返回后的 caller 路径，不把路径当作已终结。
// ---------------------------------------------------------------------------

int gpArgIndex(llvm::StringRef name);

struct CalleeClobberInfo {
  uint8_t Preserves = 0;
  uint8_t MustExternalClobber = 0;
  uint8_t MayExternalClobber = 0;
  uint16_t MustOverwriteBeforeRead = 0;
  uint16_t NoReadBeforeOverwrite = 0;
};

static constexpr std::array<const char *, 8> ClobberCandidateRegisters = {
    "RDI", "RSI", "RDX", "RCX", "R8", "R9", "R10", "R11"};

// MustOverwriteBeforeRead 的寄存器集合比上面多出返回寄存器 RAX。
static constexpr std::array<const char *, 9> MustOverwriteCandidateRegisters = {
    "RAX", "RDI", "RSI", "RDX", "RCX", "R8", "R9", "R10", "R11"};

static int clobberRegisterIndex(llvm::StringRef name) {
  for (size_t index = 0; index < ClobberCandidateRegisters.size(); ++index) {
    if (name == ClobberCandidateRegisters[index]) {
      return static_cast<int>(index);
    }
  }
  return -1;
}

// 调用点 hint 的 returns spec 是否可能描述 reg（即把 reg 钉为返回寄存器）。
// 空寄存器名、大小写别名，或子寄存器/未知别名（如 EAX 之于 RAX）都无法证明
// 与 reg 不同，一律保守按可能匹配处理；只有两个可识别的不同完整寄存器名
// 才可证明不匹配。
static bool registerSpecCouldMatchRegister(
    const NativeRegisterSlotSpec &spec, llvm::StringRef reg) {
  if (spec.Register.empty()) {
    return true;
  }
  llvm::StringRef specRegister = spec.Register;
  if (specRegister.equals_insensitive(reg)) {
    return true;
  }
  auto isCanonicalFullRegister = [](llvm::StringRef name) {
    static const char *const canonical[] = {
        "RAX", "RBX", "RCX", "RDX", "RSI", "RDI", "RBP", "RSP",
        "R8",  "R9",  "R10", "R11", "R12", "R13", "R14", "R15"};
    for (const char *candidate : canonical) {
      if (name.equals_insensitive(candidate)) {
        return true;
      }
    }
    return false;
  };
  if (isCanonicalFullRegister(specRegister) && isCanonicalFullRegister(reg)) {
    return false;
  }
  return true;
}

static uint16_t mustOverwriteRegisterBit(llvm::StringRef name) {
  for (size_t index = 0; index < MustOverwriteCandidateRegisters.size();
       ++index) {
    if (name == MustOverwriteCandidateRegisters[index]) {
      return static_cast<uint16_t>(1u << index);
    }
  }
  return 0;
}

static bool isLifterHelperCall(const llvm::CallBase &call) {
  const llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr) {
    return false;
  }
  llvm::StringRef name = callee->getName();
  return name.starts_with("notdec.") || name.starts_with("llvm.");
}

// lifter/LLVM intrinsic helper 调用是否把 @reg 作为显式操作数传入
//（如 llvm.memcpy(dst, @R8, 8, false)）。notdec.partial_read/partial_write
// 已由各自分支显式处理，不在此重复判读。
static bool helperCallTouchesRegister(const llvm::CallBase &call,
                                      llvm::StringRef reg) {
  if (!isLifterHelperCall(call)) {
    return false;
  }
  const llvm::Function *callee = call.getCalledFunction();
  if (callee != nullptr) {
    llvm::StringRef name = callee->getName();
    if (name.starts_with("notdec.partial_read.") ||
        name.starts_with("notdec.partial_write.")) {
      return false;
    }
  }
  for (const llvm::Value *argument : call.args()) {
    const llvm::Value *operand = argument->stripPointerCasts();
    if (operand != nullptr && isRegisterGlobal(operand) &&
        registerNameOf(operand) == reg) {
      return true;
    }
  }
  return false;
}

static bool isNonStandardAbiStubName(llvm::StringRef name) {
  return name == "__tls_get_addr" ||
         name.starts_with("_dl_runtime_resolve") || name == "__fentry__" ||
         name == "mcount" || name == "_mcount" ||
         name == "__cyg_profile_func_enter" ||
         name == "__cyg_profile_func_exit" || name == "__morestack";
}

static bool isStandardExternalClobberCall(const llvm::CallBase &call) {
  const llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr || !callee->isDeclaration()) {
    return false;
  }
  return !isNonStandardAbiStubName(callee->getName());
}

// 外部调用是否会 clobber reg。对 RDX 额外要求已知原型且
// MaxReturnRegisters <= 1（或 NoReturn），避免把可能返回 128 位
// {RAX, RDX} 的未知外部函数误判为 clobber RDX。
static bool externalCallClobbersRegister(const llvm::CallBase &call,
                                         llvm::StringRef reg,
                                         const NativeStackPadSlotOptions &options) {
  if (!isStandardExternalClobberCall(call)) {
    return false;
  }
  if (reg != "RDX") {
    return true;
  }
  const llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr) {
    return false;
  }
  const NativeExternalPrototype *proto =
      lookupPadExternalPrototype(options, callee->getName());
  if (proto == nullptr) {
    return false;
  }
  if (reg == "RDX") {
    for (const NativeRegisterSlotSpec &slot : proto->ReturnSlots) {
      const llvm::StringRef registerName(slot.Register);
      if (registerName.equals_insensitive("RDX") ||
          registerName.equals_insensitive("EDX") ||
          registerName.equals_insensitive("DX") ||
          registerName.equals_insensitive("DL") ||
          registerName.equals_insensitive("DH")) {
        return false;
      }
    }
  }
  return proto->MaxReturnRegisters <= 1 || proto->NoReturn;
}

// 标准外部调用是否会在不读取 reg 的前提下把它 clobber 掉。未知原型、
// 变参调用、非默认调用约定都按“可能读”保守处理。本文件级版本与
// FunctionProcessor::externalCallClobbersWithoutReading 共用同一逻辑，
// 供 computeCalleeClobberInfo 的 MustOverwrite 前向检查与
// isRegisterDeadAfter 共用。
static bool externalCallClobbersWithoutReadingInfo(
    const llvm::CallBase &call, llvm::StringRef reg,
    const NativeStackPadSlotOptions &options) {
  if (call.isInlineAsm() || !isStandardExternalClobberCall(call)) {
    return false;
  }
  const llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr || !callee->isDeclaration()) {
    return false;
  }
  if (call.getCallingConv() != llvm::CallingConv::C ||
      callee->getCallingConv() != llvm::CallingConv::C) {
    return false;
  }
  const NativeExternalPrototype *proto =
      lookupPadExternalPrototype(options, callee->getName());
  if (proto == nullptr || !proto->ParamSlots.empty()) {
    return false;
  }
  if (!proto->CallingConvention.empty() &&
      proto->CallingConvention != "sysv" &&
      proto->CallingConvention != "cdecl") {
    return false;
  }
  // SysV x86-64 ABI 下变参函数绝不通过 R10/R11 传参；只有显式
  // ParamSlots 或非 SysV 约定才可能读取它们（上面已保守拒绝）。
  if (reg == "R10" || reg == "R11") {
    return true;
  }
  if (proto->VarArg || callee->isVarArg() ||
      call.getFunctionType()->isVarArg()) {
    return false;
  }
  // 非变参 SysV/cdecl 标准外部调用绝不读取 RAX 作为输入；变参调用会
  // 读取 AL 作为 XMM 实参个数（已在上面保守拒绝）。
  if (reg == "RAX") {
    return true;
  }
  uint64_t gpArgs = proto->FixedArgs;
  if (!proto->TypedParams.empty()) {
    if (proto->TypedParams.size() != proto->FixedArgs) {
      return false;
    }
    gpArgs = 0;
    for (const NativeExternalPrototype::ValueType type : proto->TypedParams) {
      switch (type) {
      case NativeExternalPrototype::ValueType::Float:
      case NativeExternalPrototype::ValueType::Double:
        break;
      case NativeExternalPrototype::ValueType::I8:
      case NativeExternalPrototype::ValueType::I32:
      case NativeExternalPrototype::ValueType::I64:
      case NativeExternalPrototype::ValueType::PointerSized:
        ++gpArgs;
        break;
      default:
        return false;
      }
    }
  }
  int argIndex = gpArgIndex(reg);
  if (argIndex < 0) {
    return false;
  }
  return gpArgs <= static_cast<uint64_t>(argIndex);
}

static bool instructionWritesRegisterInfo(const llvm::Instruction &inst,
                                          llvm::StringRef reg) {
  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
    return isRegisterGlobal(store->getPointerOperand()) &&
           registerNameOf(store->getPointerOperand()) == reg;
  }
  auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
  if (call == nullptr) {
    return false;
  }
  std::optional<NativeRegisterPartialWriteInfo> partial =
      parseNativeRegisterPartialWrite(*call);
  return partial.has_value() && partial->Global != nullptr &&
         isRegisterGlobal(partial->Global) && partial->FullWidth == 64 &&
         registerNameOf(partial->Global) == reg;
}

static bool instructionReadsRegisterInfo(const llvm::Instruction &inst,
                                         llvm::StringRef reg) {
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
    return isRegisterGlobal(load->getPointerOperand()) &&
           registerNameOf(load->getPointerOperand()) == reg;
  }
  if (auto *rmw = llvm::dyn_cast<llvm::AtomicRMWInst>(&inst)) {
    return isRegisterGlobal(rmw->getPointerOperand()) &&
           registerNameOf(rmw->getPointerOperand()) == reg;
  }
  if (auto *cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&inst)) {
    return isRegisterGlobal(cmpxchg->getPointerOperand()) &&
           registerNameOf(cmpxchg->getPointerOperand()) == reg;
  }
  auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
  if (call == nullptr) {
    return false;
  }
  std::optional<NativeRegisterPartialReadInfo> read =
      parseNativeRegisterPartialRead(*call);
  return read.has_value() && read->Global != nullptr &&
         isRegisterGlobal(read->Global) &&
         registerNameOf(read->Global) == reg;
}

// 一条 notdec.partial_write 对 [0, fullWidthBits) 的覆盖位图（文件级
// 版本，与 FunctionProcessor::partialWriteCoverage 同逻辑）。
static uint64_t partialWriteCoverageInfo(const llvm::Instruction &inst,
                                         llvm::StringRef reg,
                                         uint64_t fullWidthBits,
                                         uint64_t coverage) {
  auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
  if (call == nullptr) {
    return coverage;
  }
  std::optional<NativeRegisterPartialWriteInfo> partial =
      parseNativeRegisterPartialWrite(*call);
  if (!partial || partial->Global == nullptr ||
      !isRegisterGlobal(partial->Global) ||
      registerNameOf(partial->Global) != reg ||
      partial->FullWidth != fullWidthBits) {
    return coverage;
  }
  if (partial->BitOffset >= 64 || partial->WriteWidth == 0) {
    return coverage;
  }
  const uint64_t clamped =
      std::min<uint64_t>(partial->WriteWidth, 64 - partial->BitOffset);
  for (uint64_t i = 0; i < clamped; ++i) {
    coverage |= uint64_t(1) << (partial->BitOffset + i);
  }
  return coverage;
}

static llvm::Value *stripCastsForClobber(llvm::Value *value) {
  while (value != nullptr) {
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      // IntToPtr 是地址构造本身，不能剥掉（会丢掉 load 的指针形状）。
      if (llvm::isa<llvm::IntToPtrInst>(cast)) {
        break;
      }
      value = cast->getOperand(0);
      continue;
    }
    break;
  }
  return value;
}

static bool valueIsFsBase(llvm::Value *value, unsigned depth) {
  if (value == nullptr || depth > 4) {
    return false;
  }
  value = stripCastsForClobber(value);
  if (auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(value)) {
    return isRegisterGlobal(load->getPointerOperand()) &&
           registerNameOf(load->getPointerOperand()) == "FS_OFFSET";
  }
  if (auto *phi = llvm::dyn_cast_or_null<llvm::PHINode>(value)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (!valueIsFsBase(incoming, depth + 1)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

// `load i64, inttoptr (load @FS_OFFSET + 40)` 形状的当前 canary 读取。
static bool valueIsFsCanaryLoad(llvm::Value *value, unsigned depth = 0) {
  if (value == nullptr || depth > 4) {
    return false;
  }
  value = stripCastsForClobber(value);
  auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
  if (load == nullptr) {
    return false;
  }
  auto *integer = llvm::dyn_cast<llvm::IntToPtrInst>(
      stripCastsForClobber(load->getPointerOperand()));
  if (integer == nullptr) {
    return false;
  }
  auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(
      stripCastsForClobber(integer->getOperand(0)));
  if (binary == nullptr || binary->getOpcode() != llvm::Instruction::Add) {
    return false;
  }
  for (unsigned index = 0; index < 2; ++index) {
    auto *constant =
        llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(index));
    if (constant != nullptr &&
        constant->getZExtValue() == 40 &&
        valueIsFsBase(binary->getOperand(1 - index), depth + 1)) {
      return true;
    }
  }
  return false;
}

static bool valueDerivesFromFsCanary(llvm::Value *value, unsigned depth = 0) {
  if (value == nullptr || depth > 4) {
    return false;
  }
  value = stripCastsForClobber(value);
  if (valueIsFsCanaryLoad(value)) {
    return true;
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    switch (binary->getOpcode()) {
    case llvm::Instruction::Sub:
    case llvm::Instruction::Xor:
    case llvm::Instruction::Add:
      return valueDerivesFromFsCanary(binary->getOperand(0), depth + 1) ||
             valueDerivesFromFsCanary(binary->getOperand(1), depth + 1);
    default:
      return false;
    }
  }
  if (auto *icmp = llvm::dyn_cast<llvm::ICmpInst>(value)) {
    return valueDerivesFromFsCanary(icmp->getOperand(0), depth + 1) ||
           valueDerivesFromFsCanary(icmp->getOperand(1), depth + 1);
  }
  return false;
}

static bool blockCallsStackChkFail(llvm::BasicBlock *block, unsigned depth) {
  if (block == nullptr || depth > 3) {
    return false;
  }
  bool sawFailCall = false;
  for (llvm::Instruction &inst : *block) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr || isLifterHelperCall(*call)) {
      continue;
    }
    const llvm::Function *callee = call->getCalledFunction();
    if (callee != nullptr && callee->getName() == "__stack_chk_fail") {
      sawFailCall = true;
      continue;
    }
    return false;
  }
  if (sawFailCall) {
    return true;
  }
  if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(block->getTerminator());
      branch != nullptr && branch->isUnconditional()) {
    return blockCallsStackChkFail(branch->getSuccessor(0), depth + 1);
  }
  return false;
}

static bool blockReturnsWithoutReading(llvm::BasicBlock *block,
                                       llvm::StringRef reg, unsigned depth) {
  if (block == nullptr || depth > 3) {
    return false;
  }
  for (llvm::Instruction &inst : *block) {
    if (instructionReadsRegisterInfo(inst, reg)) {
      return false;
    }
    // 非 helper 调用本身就可能在内部读 R（外部/内部 callee 的入口寄存器
    // 读取在本块不可见），保守拒绝整条返回路径。
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        call != nullptr && !isLifterHelperCall(*call)) {
      return false;
    }
  }
  if (llvm::isa<llvm::ReturnInst>(block->getTerminator())) {
    return true;
  }
  if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(block->getTerminator());
      branch != nullptr && branch->isUnconditional()) {
    return blockReturnsWithoutReading(branch->getSuccessor(0), reg,
                                      depth + 1);
  }
  return false;
}

// 一条 `store @R` 是否只是栈 canary 校验写。纯局部保守匹配：
//   - Case 1（值是 sub/xor/icmp 链写回）：其后到块尾无对 R 的语义读、
//     无真实调用、无再次写 R；
//   - Case 2（值是普通内存 load 的紧邻加载写）：其后同块必须有唯一一条
//     写回 @R 的 checkStore（sub/xor 的一个操作数是 FS canary load，
//     另一个是紧随其后的 load @R，或 early instcombine 前向替换后的
//     %saved_canary 本身）；原始 store 到 checkStore 之间不允许其它写 R，
//     只允许被该 bin/icmp 使用的 load @R，全程无非 helper 调用；
//     checkStore 之后到块尾无任何读写 R 或非 helper 调用；
//   - 块终结为条件分支，一后继通向只调 __stack_chk_fail 的 fail 块，另一
//     后继是（经至多几跳无条件分支）直接返回且返回前不再读 R 的 epilogue；
static bool isStackCanaryCheckWrite(llvm::StoreInst &store,
                                    llvm::StringRef reg) {
  if (!isRegisterGlobal(store.getPointerOperand()) ||
      registerNameOf(store.getPointerOperand()) != reg) {
    return false;
  }
  llvm::BasicBlock *block = store.getParent();
  if (block == nullptr) {
    return false;
  }
  auto *branch = llvm::dyn_cast<llvm::BranchInst>(block->getTerminator());
  if (branch == nullptr || !branch->isConditional() ||
      branch->getNumSuccessors() != 2) {
    return false;
  }
  bool successorsMatch = false;
  for (unsigned index = 0; index < 2; ++index) {
    llvm::BasicBlock *successor = branch->getSuccessor(index);
    if (blockCallsStackChkFail(successor, 0) &&
        blockReturnsWithoutReading(branch->getSuccessor(1 - index), reg, 0)) {
      successorsMatch = true;
      break;
    }
  }
  if (!successorsMatch) {
    return false;
  }
  llvm::Value *value = stripCastsForClobber(store.getValueOperand());
  if (llvm::isa<llvm::BinaryOperator>(value) ||
      llvm::isa<llvm::ICmpInst>(value)) {
    // Case 1：差值/icmp 直接写回后直到 terminator 不得再触碰 R。
    for (const llvm::Instruction *inst = store.getNextNode();
         inst != nullptr; inst = inst->getNextNode()) {
      if (inst == block->getTerminator()) {
        break;
      }
      if (instructionReadsRegisterInfo(*inst, reg) ||
          instructionWritesRegisterInfo(*inst, reg)) {
        return false;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
          call != nullptr && !isLifterHelperCall(*call)) {
        return false;
      }
    }
    return valueDerivesFromFsCanary(value);
  }
  // Case 2（紧邻加载写）：值是对普通（非寄存器）内存的 load，其后同块
  // 唯一一条写回 @R 的 checkStore 以 FS canary 与 load @R（或前向替换后
  // 直接以该 load 的 SSA 值）为操作数做 sub/xor，才是校验链的一环。
  auto *load = llvm::dyn_cast<llvm::LoadInst>(value);
  if (load == nullptr || load->isVolatile() || load->isAtomic() ||
      isRegisterGlobal(load->getPointerOperand())) {
    return false;
  }
  const llvm::StoreInst *checkStore = nullptr;
  const llvm::BinaryOperator *checkBin = nullptr;
  // bin 的寄存器侧操作数：同块后续 load @R，或前向替换后的 `value` 本身。
  const llvm::LoadInst *allowedRegLoad = nullptr;
  bool sawAllowedRegLoad = false;
  // 第一遍：全程禁止非 helper 调用与其它写 R，定位唯一的合格 checkStore。
  for (const llvm::Instruction *inst = store.getNextNode(); inst != nullptr;
       inst = inst->getNextNode()) {
    if (inst == block->getTerminator()) {
      break;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
        call != nullptr && !isLifterHelperCall(*call)) {
      return false;
    }
    if (!instructionWritesRegisterInfo(*inst, reg)) {
      continue;
    }
    const auto *candidate = llvm::dyn_cast<llvm::StoreInst>(inst);
    if (candidate == nullptr || checkStore != nullptr) {
      // partial_write 写 R、或第二条写 R：不允许。
      return false;
    }
    const auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(
        stripCastsForClobber(
            const_cast<llvm::Value *>(candidate->getValueOperand())));
    if (binary == nullptr || binary->getParent() != block ||
        (binary->getOpcode() != llvm::Instruction::Sub &&
         binary->getOpcode() != llvm::Instruction::Xor)) {
      return false;
    }
    const llvm::LoadInst *candidateRegLoad = nullptr;
    bool qualifies = false;
    for (unsigned index = 0; index < 2; ++index) {
      llvm::Value *fsOperand = binary->getOperand(index);
      llvm::Value *regOperand =
          stripCastsForClobber(binary->getOperand(1 - index));
      if (!valueIsFsCanaryLoad(fsOperand)) {
        continue;
      }
      if (auto *operandLoad =
              llvm::dyn_cast<llvm::LoadInst>(regOperand);
          operandLoad != nullptr &&
          isRegisterGlobal(operandLoad->getPointerOperand()) &&
          registerNameOf(operandLoad->getPointerOperand()) == reg) {
        candidateRegLoad = operandLoad;
        qualifies = true;
      } else if (regOperand == value) {
        // early instcombine 已把 store 的值前向替换给 sub/xor。
        qualifies = true;
      }
    }
    if (!qualifies) {
      return false;
    }
    checkStore = candidate;
    checkBin = binary;
    allowedRegLoad = candidateRegLoad;
  }
  if (checkStore == nullptr) {
    return false;
  }
  // load @R 只允许被该 bin/icmp 使用（前向替换形态下根本没有这条 load）。
  if (allowedRegLoad != nullptr) {
    for (const llvm::User *user : allowedRegLoad->users()) {
      if (user != checkBin && !llvm::isa<llvm::ICmpInst>(user)) {
        return false;
      }
    }
  }
  // 第二遍：校验 store 与 checkStore 之间、以及 checkStore 之后到
  // terminator 的读写纪律（非 helper 调用已在第一遍全程拒绝）。
  bool pastCheckStore = false;
  for (const llvm::Instruction *inst = store.getNextNode(); inst != nullptr;
       inst = inst->getNextNode()) {
    if (inst == block->getTerminator()) {
      break;
    }
    if (inst == checkStore) {
      pastCheckStore = true;
      continue;
    }
    if (instructionWritesRegisterInfo(*inst, reg)) {
      return false;
    }
    if (instructionReadsRegisterInfo(*inst, reg)) {
      if (pastCheckStore || inst != allowedRegLoad) {
        return false;
      }
      sawAllowedRegLoad = true;
    }
  }
  // bin 的寄存器侧若是 load @R，它必须是本块 store 之后的同块 load；
  // 前向替换形态没有这条 load，不要求。
  return allowedRegLoad == nullptr || sawAllowedRegLoad;
}

static std::map<const llvm::Function *, CalleeClobberInfo>
computeCalleeClobberInfo(llvm::Module &module,
                         const NativeStackPadSlotOptions &options) {
  std::map<const llvm::Function *, CalleeClobberInfo> result;
  std::vector<const llvm::Function *> defined;
  for (llvm::Function &function : module) {
    if (!function.isDeclaration()) {
      defined.push_back(&function);
      result.emplace(&function, CalleeClobberInfo());
    }
  }
  if (defined.empty()) {
    return result;
  }
  // 反向调用图边（callee -> 直接调用者），与具体寄存器无关。
  std::map<const llvm::Function *, std::vector<const llvm::Function *>>
      callersOf;
  for (const llvm::Function *function : defined) {
    for (const llvm::Instruction &inst : llvm::instructions(*function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || isLifterHelperCall(*call)) {
        continue;
      }
      const llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && result.count(callee) != 0) {
        callersOf[callee].push_back(function);
      }
    }
  }
  // Preserves：本地种子（写 R 或外调/间接调）沿反向调用图传播。
  for (size_t index = 0; index < ClobberCandidateRegisters.size(); ++index) {
    llvm::StringRef reg = ClobberCandidateRegisters[index];
    std::set<const llvm::Function *> bad;
    std::vector<const llvm::Function *> work;
    auto markBad = [&](const llvm::Function *function) {
      if (bad.insert(function).second) {
        work.push_back(function);
      }
    };
    for (const llvm::Function *function : defined) {
      bool localBad = false;
      for (const llvm::Instruction &inst : llvm::instructions(*function)) {
        if (instructionWritesRegisterInfo(inst, reg)) {
          localBad = true;
          break;
        }
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr || isLifterHelperCall(*call)) {
          continue;
        }
        const llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr || result.count(callee) == 0) {
          localBad = true;
          break;
        }
      }
      if (localBad) {
        markBad(function);
      }
    }
    for (size_t cursor = 0; cursor < work.size(); ++cursor) {
      auto found = callersOf.find(work[cursor]);
      if (found == callersOf.end()) {
        continue;
      }
      for (const llvm::Function *caller : found->second) {
        markBad(caller);
      }
    }
    uint8_t bit = static_cast<uint8_t>(1u << index);
    for (const llvm::Function *function : defined) {
      if (bad.count(function) == 0) {
        result[function].Preserves =
            static_cast<uint8_t>(result[function].Preserves | bit);
      }
    }
  }
  // Must/May 反向扫描：mayMode=false 时只有 Must 内部调用算 clobber 停止；
  // mayMode=true 时 May（以及 Must）内部调用也算。
  // 例外（!mayMode，非 RDX）：顺序为「必达外调 -> May 内部调用 -> ret」
  // 时，May 调用只是尾随噪声，须穿过它继续向回溯寻找前序必达外调
  // （见下方分支注释）；裸 May 本身不置 sawClobber，不升级为 Must。
  auto scanClobber = [&](const llvm::Function *function, llvm::StringRef reg,
                         bool mayMode) -> bool {
    struct WorkItem {
      llvm::BasicBlock *Block = nullptr;
      llvm::Instruction *Stop = nullptr;
      bool FullBlock = false;
    };
    std::vector<llvm::Instruction *> returns;
    auto *mutableFunction = const_cast<llvm::Function *>(function);
    for (llvm::Instruction &inst : llvm::instructions(*mutableFunction)) {
      if (llvm::isa<llvm::ReturnInst>(&inst)) {
        returns.push_back(&inst);
      }
    }
    if (returns.empty()) {
      return false;
    }
    int regIndex = clobberRegisterIndex(reg);
    uint8_t bit = static_cast<uint8_t>(1u << regIndex);
    std::vector<WorkItem> work;
    for (llvm::Instruction *ret : returns) {
      work.push_back({ret->getParent(), ret, false});
    }
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visited;
    constexpr size_t MaxInstructions = 32768;
    size_t scanned = 0;
    bool sawClobber = false;
    bool allClobbered = true;
    while (!work.empty()) {
      WorkItem item = work.back();
      work.pop_back();
      if (item.Block == nullptr) {
        allClobbered = false;
        continue;
      }
      if (item.FullBlock && !visited.insert(item.Block).second) {
        continue;
      }
      llvm::Instruction *inst =
          item.FullBlock ? item.Block->getTerminator() : item.Stop;
      bool stopped = false;
      for (; inst != nullptr; inst = inst->getPrevNode()) {
        if (++scanned > MaxInstructions) {
          allClobbered = false;
          stopped = true;
          break;
        }
        if (instructionWritesRegisterInfo(*inst, reg)) {
          auto *store = llvm::dyn_cast<llvm::StoreInst>(inst);
          if (store != nullptr && isStackCanaryCheckWrite(*store, reg)) {
            continue;
          }
          allClobbered = false;
          stopped = true;
          break;
        }
        auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
        if (call == nullptr || isLifterHelperCall(*call)) {
          continue;
        }
        const llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr && !callee->isDeclaration()) {
          auto found = result.find(callee);
          if (found != result.end()) {
            const CalleeClobberInfo &info = found->second;
            if ((info.Preserves & bit) != 0) {
              continue;
            }
            if ((info.MustExternalClobber & bit) != 0 ||
                (mayMode && (info.MayExternalClobber & bit) != 0)) {
              sawClobber = true;
              stopped = true;
              break;
            }
            // !mayMode 穿透尾随 May 调用：如 fwrite -> May 内部调用 -> ret，
            // 前序 fwrite 已是必达 clobber，停在 May 处会漏掉 Must。
            // 不置 sawClobber，避免把裸 May 误升为 Must；穿透后若走到
            // 入口仍无 clobber，allClobbered 照常被清零。
            // RDX 是 ABI 返回寄存器（其余候选已不含 RAX），May 调用可能
            // 刚写回返回值，仍停步拒绝；May==0 的纯写非 Preserve 调用
            // 也不穿透，落下方拒绝。
            if (!mayMode && reg != "RDX" &&
                (info.MayExternalClobber & bit) != 0) {
              continue;
            }
          }
          allClobbered = false;
          stopped = true;
          break;
        }
        if (externalCallClobbersRegister(*call, reg, options)) {
          sawClobber = true;
          stopped = true;
          break;
        }
        allClobbered = false;
        stopped = true;
        break;
      }
      if (stopped) {
        continue;
      }
      if (llvm::pred_empty(item.Block)) {
        allClobbered = false;
        continue;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(item.Block)) {
        work.push_back({predecessor, nullptr, true});
      }
    }
    return mayMode ? sawClobber : (allClobbered && sawClobber);
  };
  // MustOverwriteBeforeRead 前向检查：从入口出发，每条到达的指令依次
  // 检查全宽写/partial_write 覆盖、寄存器读、非 helper 调用与终结；
  // 任一路径在覆写前读 R、返回、或遇上不能证明 killed 的调用都返回
  // false。active 集合拒绝环/回边，块数/指令数双上限保证有界。
  auto mustOverwriteBeforeRead = [&](const llvm::Function *function,
                                     llvm::StringRef reg) -> bool {
    if (function == nullptr || function->isDeclaration() ||
        function->empty()) {
      return false;
    }
    uint16_t bit = mustOverwriteRegisterBit(reg);
    if (bit == 0) {
      return false;
    }
    const llvm::DataLayout &layout =
        function->getParent()->getDataLayout();
    constexpr size_t MaxBlocks = 64;
    constexpr size_t MaxInstructions = 4096;
    llvm::SmallPtrSet<llvm::BasicBlock *, 16> active;
    std::set<std::tuple<llvm::BasicBlock *, llvm::Instruction *, uint64_t>>
        done;
    size_t blocks = 0;
    size_t scanned = 0;
    std::function<bool(llvm::BasicBlock *, llvm::Instruction *, uint64_t)>
        visit = [&](llvm::BasicBlock *block, llvm::Instruction *inst,
                    uint64_t coverage) -> bool {
      if (block == nullptr || active.count(block) != 0) {
        return false;
      }
      auto doneKey = std::make_tuple(block, inst, coverage);
      if (done.count(doneKey) != 0) {
        return true;
      }
      if (++blocks > MaxBlocks) {
        return false;
      }
      active.insert(block);
      auto succeed = [&]() {
        active.erase(block);
        done.insert(doneKey);
        return true;
      };
      for (; inst != nullptr; inst = inst->getNextNode()) {
        if (++scanned > MaxInstructions) {
          active.erase(block);
          return false;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst);
            store != nullptr &&
            isRegisterGlobal(store->getPointerOperand()) &&
            registerNameOf(store->getPointerOperand()) == reg) {
          std::optional<uint64_t> storedBytes =
              fixedStoreBytes(layout,
                              store->getValueOperand()->getType());
          if (!storedBytes || *storedBytes == 0) {
            active.erase(block);
            return false;
          }
          if (*storedBytes >= 8) {
            return succeed();
          }
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
          const llvm::Function *callee = call->getCalledFunction();
          if (callee != nullptr &&
              callee->getName().starts_with("notdec.partial_write.")) {
            auto parsed = parseNativeRegisterPartialWrite(*call);
            if (!parsed || parsed->Global == nullptr ||
                !isRegisterGlobal(parsed->Global) ||
                parsed->FullWidth != 64 || parsed->BitOffset > 64 ||
                parsed->WriteWidth == 0 ||
                parsed->WriteWidth > 64 - parsed->BitOffset ||
                parsed->Value == nullptr ||
                !parsed->Value->getType()->isIntegerTy(
                    parsed->WriteWidth)) {
              active.erase(block);
              return false;
            }
          }
        }
        coverage = partialWriteCoverageInfo(*inst, reg, 64, coverage);
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst);
            store != nullptr &&
            isRegisterGlobal(store->getPointerOperand()) &&
            registerNameOf(store->getPointerOperand()) == reg) {
          std::optional<uint64_t> valueBits =
              fixedStoreBits(layout,
                             store->getValueOperand()->getType());
          if (!valueBits || *valueBits == 0) {
            active.erase(block);
            return false;
          }
          uint64_t storedBits = std::min<uint64_t>(*valueBits, 64);
          for (uint64_t storedBit = 0; storedBit < storedBits;
               ++storedBit) {
            coverage |= uint64_t(1) << storedBit;
          }
        }
        if (coverage == ~uint64_t(0)) {
          return succeed();
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
          const llvm::Function *callee = call->getCalledFunction();
          if (callee != nullptr &&
              callee->getName().starts_with("notdec.partial_read.")) {
            auto parsed = parseNativeRegisterPartialRead(*call);
            if (!parsed || !isRegisterGlobal(parsed->Global) ||
                parsed->FullWidth != 64 || parsed->BitOffset > 64 ||
                parsed->ReadWidth > 64 - parsed->BitOffset ||
                !call->getType()->isIntegerTy(parsed->ReadWidth)) {
              active.erase(block);
              return false;
            }
            if (registerNameOf(parsed->Global) == reg) {
              uint64_t readMask = 0;
              const uint64_t clamped = std::min<uint64_t>(
                  parsed->ReadWidth, 64 - parsed->BitOffset);
              for (uint64_t i = 0; i < clamped; ++i) {
                readMask |= uint64_t(1) << (parsed->BitOffset + i);
              }
              if ((readMask & ~coverage) != 0) {
                active.erase(block);
                return false;
              }
            }
          }
        }
        if (instructionReadsRegisterInfo(*inst, reg)) {
          active.erase(block);
          return false;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
            call != nullptr && helperCallTouchesRegister(*call, reg)) {
          active.erase(block);
          return false;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
            call != nullptr && !isLifterHelperCall(*call)) {
          const llvm::Function *callee = call->getCalledFunction();
          bool killed = false;
          if (callee != nullptr && !callee->isDeclaration()) {
            auto found = result.find(callee);
            killed = found != result.end() &&
                     (found->second.MustOverwriteBeforeRead & bit) != 0;
          } else if (externalCallClobbersWithoutReadingInfo(*call, reg,
                                                            options)) {
            killed = true;
          }
          if (killed) {
            return succeed();
          }
          active.erase(block);
          return false;
        }
        if (llvm::isa<llvm::ReturnInst>(inst) ||
            llvm::isa<llvm::UnreachableInst>(inst)) {
          active.erase(block);
          return false;
        }
        if (inst->isTerminator()) {
          if (inst->getNumSuccessors() == 0) {
            active.erase(block);
            return false;
          }
          for (unsigned successor = 0;
               successor < inst->getNumSuccessors(); ++successor) {
            llvm::BasicBlock *next = inst->getSuccessor(successor);
            if (!visit(next, &next->front(), coverage)) {
              active.erase(block);
              return false;
            }
          }
          return succeed();
        }
      }
      active.erase(block);
      return false;
    };
    return visit(const_cast<llvm::BasicBlock *>(
                     &function->getEntryBlock()),
                 const_cast<llvm::Instruction *>(
                     &function->getEntryBlock().front()),
                 0);
  };
  for (unsigned round = 0; round < 16; ++round) {
    bool changed = false;
    for (const llvm::Function *function : defined) {
      CalleeClobberInfo &info = result[function];
      for (size_t index = 0; index < ClobberCandidateRegisters.size();
           ++index) {
        uint8_t bit = static_cast<uint8_t>(1u << index);
        llvm::StringRef reg = ClobberCandidateRegisters[index];
        if ((info.MustExternalClobber & bit) == 0 &&
            scanClobber(function, reg, false)) {
          info.MustExternalClobber =
              static_cast<uint8_t>(info.MustExternalClobber | bit);
          changed = true;
        }
        if ((info.MayExternalClobber & bit) == 0 &&
            scanClobber(function, reg, true)) {
          info.MayExternalClobber =
              static_cast<uint8_t>(info.MayExternalClobber | bit);
          changed = true;
        }
      }
      for (size_t index = 0; index < MustOverwriteCandidateRegisters.size();
           ++index) {
        uint16_t bit = static_cast<uint16_t>(1u << index);
        llvm::StringRef reg = MustOverwriteCandidateRegisters[index];
        if ((info.MustOverwriteBeforeRead & bit) == 0 &&
            mustOverwriteBeforeRead(function, reg)) {
          info.MustOverwriteBeforeRead =
              static_cast<uint16_t>(info.MustOverwriteBeforeRead | bit);
          changed = true;
        }
      }
    }
    if (!changed) {
      break;
    }
  }
  // NoReadBeforeOverwrite 前向检查：从入口沿 CFG 有界遍历，验证每条
  // 可达路径在读到 reg 之前要么本地全宽覆写、要么被不读它的外部调用或
  // 已知 MustOverwriteBeforeRead 的内部调用截断，要么在 return/
  // unreachable 早退。内部调用只有在 noReadSet 内才允许穿透继续检查
  // 调用后的指令（不更新 coverage，因为 callee 可能未覆写直接返回）。
  // 循环/回边状态重复时不产生新读，按安全性质直接通过；超预算 fail-closed。
  auto checkNoReadBeforeOverwrite =
      [&](const llvm::Function *function, llvm::StringRef reg,
          const std::set<const llvm::Function *> &noReadSet) -> bool {
    if (function == nullptr || function->isDeclaration() ||
        function->empty()) {
      return false;
    }
    uint16_t bit = mustOverwriteRegisterBit(reg);
    if (bit == 0) {
      return false;
    }
    const llvm::DataLayout &layout = function->getParent()->getDataLayout();
    constexpr size_t MaxBlocks = 128;
    constexpr size_t MaxInstructions = 8192;
    using State = std::pair<llvm::BasicBlock *, uint64_t>;
    std::set<State> activeStates;
    std::set<State> doneStates;
    size_t blocks = 0;
    size_t scanned = 0;
    auto partialMask = [](uint64_t bitOffset, uint64_t width) {
      if (bitOffset >= 64 || width == 0) {
        return uint64_t{0};
      }
      uint64_t clamped = std::min<uint64_t>(width, 64 - bitOffset);
      uint64_t mask = 0;
      for (uint64_t i = 0; i < clamped; ++i) {
        mask |= uint64_t{1} << (bitOffset + i);
      }
      return mask;
    };
    std::function<bool(llvm::BasicBlock *, uint64_t)> visit =
        [&](llvm::BasicBlock *block, uint64_t coverage) -> bool {
      if (block == nullptr) {
        return false;
      }
      State state(block, coverage);
      if (doneStates.count(state) != 0 ||
          activeStates.count(state) != 0) {
        return true;
      }
      if (++blocks > MaxBlocks) {
        return false;
      }
      activeStates.insert(state);
      auto fail = [&]() {
        activeStates.erase(state);
        return false;
      };
      auto succeed = [&]() {
        activeStates.erase(state);
        doneStates.insert(state);
        return true;
      };
      for (llvm::Instruction *inst = &block->front(); inst != nullptr;
           inst = inst->getNextNode()) {
        if (++scanned > MaxInstructions) {
          return fail();
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
          if (isRegisterGlobal(store->getPointerOperand()) &&
              registerNameOf(store->getPointerOperand()) == reg) {
            std::optional<uint64_t> valueBits =
                fixedStoreBits(layout,
                               store->getValueOperand()->getType());
            if (!valueBits || *valueBits == 0) {
              return fail();
            }
            if (*valueBits >= 64) {
              coverage = ~uint64_t{0};
              return succeed();
            }
            coverage |= partialMask(0, *valueBits);
            if (coverage == ~uint64_t{0}) {
              return succeed();
            }
          }
          continue;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
          if (isRegisterGlobal(load->getPointerOperand()) &&
              registerNameOf(load->getPointerOperand()) == reg &&
              coverage != ~uint64_t{0}) {
            return fail();
          }
          continue;
        }
        if (auto *rmw = llvm::dyn_cast<llvm::AtomicRMWInst>(inst)) {
          if (isRegisterGlobal(rmw->getPointerOperand()) &&
              registerNameOf(rmw->getPointerOperand()) == reg) {
            return fail();
          }
          continue;
        }
        if (auto *cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(inst)) {
          if (isRegisterGlobal(cmpxchg->getPointerOperand()) &&
              registerNameOf(cmpxchg->getPointerOperand()) == reg) {
            return fail();
          }
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
          const llvm::Function *callee = call->getCalledFunction();
          if (callee != nullptr) {
            llvm::StringRef name = callee->getName();
            if (name.starts_with("notdec.partial_write.")) {
              auto parsed = parseNativeRegisterPartialWrite(*call);
              if (!parsed || parsed->Global == nullptr ||
                  !isRegisterGlobal(parsed->Global) ||
                  parsed->FullWidth != 64 || parsed->BitOffset > 64 ||
                  parsed->WriteWidth == 0 ||
                  parsed->WriteWidth > 64 - parsed->BitOffset ||
                  parsed->Value == nullptr ||
                  !parsed->Value->getType()->isIntegerTy(
                      parsed->WriteWidth)) {
                return fail();
              }
              if (registerNameOf(parsed->Global) == reg) {
                coverage |=
                    partialMask(parsed->BitOffset, parsed->WriteWidth);
                if (coverage == ~uint64_t{0}) {
                  return succeed();
                }
              }
              continue;
            }
            if (name.starts_with("notdec.partial_read.")) {
              auto parsed = parseNativeRegisterPartialRead(*call);
              if (!parsed || parsed->Global == nullptr ||
                  !isRegisterGlobal(parsed->Global) ||
                  parsed->FullWidth != 64 || parsed->BitOffset > 64 ||
                  parsed->ReadWidth == 0 ||
                  parsed->ReadWidth > 64 - parsed->BitOffset ||
                  !call->getType()->isIntegerTy(parsed->ReadWidth)) {
                return fail();
              }
              if (registerNameOf(parsed->Global) == reg) {
                uint64_t readMask =
                    partialMask(parsed->BitOffset, parsed->ReadWidth);
                if ((readMask & ~coverage) != 0) {
                  return fail();
                }
              }
              continue;
            }
          }
          if (isLifterHelperCall(*call)) {
            if (helperCallTouchesRegister(*call, reg)) {
              return fail();
            }
            continue;
          }
          if (call->isInlineAsm() || callee == nullptr ||
              call->isTerminator()) {
            return fail();
          }
          if (callee->isDeclaration()) {
            if (externalCallClobbersWithoutReadingInfo(*call, reg, options)) {
              return succeed();
            }
            return fail();
          }
          auto found = result.find(callee);
          if (found != result.end() &&
              (found->second.MustOverwriteBeforeRead & bit) != 0) {
            return succeed();
          }
          if (noReadSet.count(callee) != 0) {
            continue;
          }
          return fail();
        }
        if (llvm::isa<llvm::ReturnInst>(inst) ||
            llvm::isa<llvm::UnreachableInst>(inst)) {
          return succeed();
        }
        if (inst->isTerminator()) {
          if (inst->getNumSuccessors() == 0) {
            return fail();
          }
          for (unsigned successor = 0;
               successor < inst->getNumSuccessors(); ++successor) {
            if (!visit(inst->getSuccessor(successor), coverage)) {
              return fail();
            }
          }
          return succeed();
        }
      }
      return fail();
    };
    return visit(
        const_cast<llvm::BasicBlock *>(&function->getEntryBlock()), 0);
  };
  // NoReadBeforeOverwrite 最大不动点：从“所有已定义函数都满足”开始
  // 单调收缩，每轮剔除未通过前向检查的函数，最多 16 轮；未收敛时本
  // 寄存器整轮放弃（清空），绝不留乐观位。
  for (size_t index = 0; index < MustOverwriteCandidateRegisters.size();
       ++index) {
    llvm::StringRef reg = MustOverwriteCandidateRegisters[index];
    uint16_t bit = static_cast<uint16_t>(1u << index);
    std::set<const llvm::Function *> noReadSet(defined.begin(),
                                               defined.end());
    bool converged = false;
    for (unsigned round = 0; round < 16; ++round) {
      std::set<const llvm::Function *> next;
      bool changed = false;
      for (const llvm::Function *function : noReadSet) {
        if (checkNoReadBeforeOverwrite(function, reg, noReadSet)) {
          next.insert(function);
        } else {
          changed = true;
        }
      }
      noReadSet.swap(next);
      if (!changed) {
        converged = true;
        break;
      }
    }
    if (!converged) {
      noReadSet.clear();
    }
    for (const llvm::Function *function : noReadSet) {
      result[function].NoReadBeforeOverwrite = static_cast<uint16_t>(
          result[function].NoReadBeforeOverwrite | bit);
    }
  }
  return result;
}


// value 是否被当作内存指针使用（或经过算术/phi 之后被当作指针），
// 同时记录"从 value 到访存点累积的常量偏移"。
//
// 只回答"有没有访存"不够：`lea rbp,[rsp-0x58]` 也是 SP 派生值，但它指向的
// 是本地栈槽，`[rbp+0x20]` 仍然在 entry_sp 以下，不会读到栈实参。是否越界
// 取决于累积偏移，所以这里一起算出来。
struct MemoryAccessProbe {
  bool Found = false;
  // 偏移不是常量（变量加法、未知指针算术…）：无法界定访问位置。
  bool Unbounded = false;
  int64_t MaxDelta = std::numeric_limits<int64_t>::min();

  void note(int64_t delta) {
    Found = true;
    MaxDelta = std::max(MaxDelta, delta);
  }
  void noteUnbounded() {
    Found = true;
    Unbounded = true;
  }
  int64_t outreach() const {
    return MaxDelta == std::numeric_limits<int64_t>::min() ? 0 : MaxDelta;
  }
};

void probeMemoryAccessOffset(llvm::Value *value,
                            llvm::SmallPtrSetImpl<llvm::Value *> &seen,
                            int64_t delta, unsigned depth,
                            MemoryAccessProbe &probe) {
  if (value == nullptr || depth > 8 || !seen.insert(value).second) {
    return;
  }
  for (llvm::User *user : value->users()) {
    auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
    if (inst == nullptr) {
      continue;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
      if (load->getPointerOperand()->stripPointerCasts() == value) {
        probe.note(delta);
      }
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
      if (store->getPointerOperand()->stripPointerCasts() == value) {
        probe.note(delta);
      }
      continue;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(inst)) {
      if (gep->getPointerOperand()->stripPointerCasts() != value) {
        continue;
      }
      llvm::APInt byteOffset(
          gep->getModule()->getDataLayout().getIndexSizeInBits(
              gep->getPointerAddressSpace()),
          0);
      if (gep->hasAllConstantIndices() &&
          gep->accumulateConstantOffset(gep->getModule()->getDataLayout(),
                                        byteOffset)) {
        probeMemoryAccessOffset(gep, seen, delta + byteOffset.getSExtValue(),
                                depth + 1, probe);
      } else {
        probe.noteUnbounded();
      }
      continue;
    }
    if (llvm::isa<llvm::CastInst>(inst) || llvm::isa<llvm::PHINode>(inst) ||
        llvm::isa<llvm::SelectInst>(inst)) {
      probeMemoryAccessOffset(inst, seen, delta, depth + 1, probe);
      continue;
    }
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst);
    if (binary == nullptr) {
      continue;
    }
    llvm::Value *other = binary->getOperand(0) == value ? binary->getOperand(1)
                                                        : binary->getOperand(0);
    auto *constant = llvm::dyn_cast<llvm::ConstantInt>(other);
    switch (binary->getOpcode()) {
    case llvm::Instruction::Add:
      if (constant != nullptr) {
        probeMemoryAccessOffset(inst, seen, delta + constant->getSExtValue(),
                                depth + 1, probe);
      } else {
        probe.noteUnbounded();
      }
      break;
    case llvm::Instruction::Sub:
      // 只有 value 是被减数时偏移方向才确定。
      if (constant != nullptr && binary->getOperand(0) == value) {
        probeMemoryAccessOffset(inst, seen, delta - constant->getSExtValue(),
                                depth + 1, probe);
      } else {
        probe.noteUnbounded();
      }
      break;
    case llvm::Instruction::And:
      // 对齐掩码只会让地址不高于原值，偏移上界不变。
      probeMemoryAccessOffset(inst, seen, delta, depth + 1, probe);
      break;
    default:
      probe.noteUnbounded();
      break;
    }
  }
}

// `load @RBP` 的到达定义值：每条路径停在最近的一次写。
struct RbpReachingValue {
  // 整寄存器写时为 store 的值；看不全的 part 写时为 nullptr。
  llvm::Value *Value = nullptr;
  // 这次写已经把 RBP 变成"不可能是 64 位栈地址"的值：常量 0 写进
  // offset >= 32 的高半部分（`mov ebp, x` 的零扩展就是这条）。
  // 此时 RBP 只可能是一个 < 2^32 的偏移，不可能是 entry_sp 坐标系里的地址。
  bool KillsStackPointer = false;
};

// 判断一次 partial_write 是"整寄存器写"、"清掉指针高位"还是"看不全"。
// 返回 true 表示已把这次写归类完（整写 / 清高位），false 表示看不全。
bool classifyPartialWrite(const NativeRegisterPartialWriteInfo &partial,
                          RbpReachingValue &value) {
  if (!isRegisterGlobal(partial.Global) || partial.FullWidth != 64) {
    return false;
  }
  if (partial.BitOffset == 0 && partial.WriteWidth == partial.FullWidth) {
    value.Value = partial.Value;
    return true;
  }
  // `mov ebp,x` 的零扩展由 lifter 单独发一次"常量 0 写到 offset 32"的
  // part 写表示；只有这次写才真的把 RBP 变成 < 2^32 的偏移。低 32 位那次
  // part 写本身不清高位，所以不能单独据此判定安全。
  if (auto *constant =
          llvm::dyn_cast_or_null<llvm::ConstantInt>(partial.Value)) {
    if (constant->isZero() && partial.BitOffset >= 32) {
      value.KillsStackPointer = true;
      return true;
    }
  }
  return false;
}

struct RbpReachingValues {
  std::vector<RbpReachingValue> Values;
  // 路径太多 / 有看不清的 part 写：不能证明定义集完整。
  bool Unresolved = false;
  // 某条路径一直到函数入口都没有再写 RBP：值是调用者的 RBP。
  bool ReachedEntry = false;
};

void collectRbpReachingValues(llvm::LoadInst &load,
                              RbpReachingValues &result) {
  constexpr size_t MaxBlocks = 64;
  constexpr size_t MaxValues = 16;
  std::vector<llvm::BasicBlock *> work{load.getParent()};
  llvm::SmallPtrSet<llvm::BasicBlock *, 16> visited;
  while (!work.empty()) {
    llvm::BasicBlock *block = work.back();
    work.pop_back();
    if (!visited.insert(block).second) {
      continue;
    }
    if (visited.size() > MaxBlocks) {
      result.Unresolved = true;
      break;
    }
    bool pathStopped = false;
    llvm::Instruction *inst = block == load.getParent() ? load.getPrevNode()
                                                        : block->getTerminator();
    for (; inst != nullptr; inst = inst->getPrevNode()) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
        if (registerNameOf(store->getPointerOperand()) != "RBP") {
          continue;
        }
        RbpReachingValue value;
        value.Value = store->getValueOperand();
        result.Values.push_back(value);
        pathStopped = true;
        break;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
        std::optional<NativeRegisterPartialWriteInfo> partial =
            parseNativeRegisterPartialWrite(*call);
        if (!partial || partial->Global == nullptr ||
            registerNameOf(partial->Global) != "RBP") {
          continue;
        }
        RbpReachingValue value;
        if (!classifyPartialWrite(*partial, value)) {
          result.Unresolved = true;
        }
        result.Values.push_back(value);
        pathStopped = true;
        break;
      }
    }
    if (pathStopped) {
      if (result.Values.size() > MaxValues) {
        result.Unresolved = true;
        break;
      }
      continue;
    }
    if (llvm::pred_empty(block)) {
      result.ReachedEntry = true;
      continue;
    }
    for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
      work.push_back(predecessor);
    }
  }
}

// 兜底：函数里所有写 RBP 的值（不分路径、不管是否到达）。
// 到达定义集不完整（路径太多 / 有看不清的 part 写）时用它证明"没有一个
// 写能落进栈实参区"。它比到达定义集更宽，所以只会多标，不会漏标。
void collectAllRbpWrites(llvm::Function &function,
                         std::vector<RbpReachingValue> &out,
                         bool &overflow) {
  constexpr size_t MaxWrites = 64;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    RbpReachingValue value;
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (registerNameOf(store->getPointerOperand()) != "RBP") {
        continue;
      }
      value.Value = store->getValueOperand();
    } else if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      std::optional<NativeRegisterPartialWriteInfo> partial =
          parseNativeRegisterPartialWrite(*call);
      if (!partial || partial->Global == nullptr ||
          registerNameOf(partial->Global) != "RBP") {
        continue;
      }
      if (!classifyPartialWrite(*partial, value)) {
        value = RbpReachingValue();
      }
    } else {
      continue;
    }
    out.push_back(value);
    if (out.size() > MaxWrites) {
      overflow = true;
      return;
    }
  }
}

// 这个 RBP 值（配合访问偏移）是否可能落进本函数的栈实参区。
bool rbpValueReachesStackArguments(const RbpReachingValue &value,
                                   const NativeStackAddressAnalysis &addresses,
                                   const MemoryAccessProbe &probe,
                                   uint64_t stackShift) {
  if (value.KillsStackPointer) {
    return false;
  }
  // 看不全的 part 写：高位可能是之前的栈基址。
  if (value.Value == nullptr) {
    return true;
  }
  std::optional<NativeStackAddress> address =
      addresses.addressForIntegerValue(value.Value);
  if (!address) {
    // 不是可解析的栈地址。这里不再把"从栈上读回来的值"当成可疑：栈槽里
    // 装的更常见的是栈实参本身或普通局部变量，把它们当可疑会让几乎每个
    // 保存/恢复 RBP 的函数都被标 Incomplete，而"spill 后再装回 RBP"这类
    // 形态与现有直接地址路径一样，属于已知不覆盖的别名盲区。
    return false;
  }
  switch (address->Kind) {
  case NativeStackAddressKind::NativeFrame:
    // 本地栈帧（相位 2 之后才出现），永远在 entry_sp 以下。
    return false;
  case NativeStackAddressKind::RelativeStackPointer:
    // 对齐过的 SP 基址：与 entry_sp 的换算未知，保守。
    return true;
  case NativeStackAddressKind::EntryStackPointer:
    if (probe.Unbounded) {
      return true;
    }
    return address->Offset + probe.outreach() >=
           static_cast<int64_t>(stackShift);
  }
  return false;
}

// x86-64 SysV GP 实参寄存器下标（供外部调用 clobber 判定等复用）。
int gpArgIndex(llvm::StringRef name) {
  static const llvm::StringRef names[] = {"RDI", "RSI", "RDX",
                                          "RCX", "R8",  "R9"};
  for (int i = 0; i < 6; ++i) {
    if (name == names[i]) {
      return i;
    }
  }
  return -1;
}

llvm::Value *stripValueCasts(llvm::Value *value) {
  while (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    value = cast->getOperand(0);
  }
  return value;
}

// D = callee 实际会读的栈字节数（从 entry_sp + StackShift 起算）。
// 用“读到的最高偏移 + size - StackShift”当下界：删掉没人读的 store 是无害的
// （SP 效果保留），所以下界足够安全；变参和栈地址逃逸才是不安全的情况。
std::optional<uint64_t> externalPrototypeFixedStackBytesForPad(
    const NativeExternalPrototype &proto) {
  if (proto.VarArg || !proto.ParamSlots.empty()) {
    return std::nullopt;
  }
  if (!proto.CallingConvention.empty() && proto.CallingConvention != "sysv" &&
      proto.CallingConvention != "cdecl") {
    return std::nullopt;
  }
  if (proto.TypedParams.empty()) {
    // 没有类型表时无法排除 long double / 大结构体等显式栈参（即使
    // FixedArgs <= 6 也可能落在栈上），只有零固定参数才能确定栈字节数为 0。
    if (proto.FixedArgs == 0) {
      return uint64_t{0};
    }
    return std::nullopt;
  }
  if (proto.TypedParams.size() != proto.FixedArgs) {
    return std::nullopt;
  }
  uint64_t gpUsed = 0;
  uint64_t xmmUsed = 0;
  uint64_t stackBytes = 0;
  for (const NativeExternalPrototype::ValueType type : proto.TypedParams) {
    switch (type) {
    case NativeExternalPrototype::ValueType::I8:
    case NativeExternalPrototype::ValueType::I32:
    case NativeExternalPrototype::ValueType::I64:
    case NativeExternalPrototype::ValueType::PointerSized:
      if (gpUsed < 6) {
        ++gpUsed;
      } else {
        stackBytes += 8;
      }
      break;
    case NativeExternalPrototype::ValueType::Float:
    case NativeExternalPrototype::ValueType::Double:
      if (xmmUsed < 8) {
        ++xmmUsed;
      } else {
        stackBytes += 8;
      }
      break;
    case NativeExternalPrototype::ValueType::LongDouble:
      stackBytes = llvm::alignTo(stackBytes, 16);
      stackBytes += 16;
      break;
    case NativeExternalPrototype::ValueType::Vector128:
      if (xmmUsed < 8) {
        ++xmmUsed;
      } else {
        stackBytes = llvm::alignTo(stackBytes, 16);
        stackBytes += 16;
      }
      break;
    }
  }
  return stackBytes;
}

// 函数级前向 @RSP 污点检查：起点为所有读 @RSP 的 LoadInst，以及
// addressForIntegerValue 解析为 RelativeStackPointer 的指令；沿 SSA users()
// 穿透 BinaryOperator / CastInst / PHINode / SelectInst / FreezeInst / GEP /
// IntToPtr 做有界 BFS（上限 512 节点）。污点指针被 LoadInst 当作指针消费时，
// 若 addressForPointer 不能解析成常量栈偏移（动态/下标 @RSP 读、循环 PHI
// 指针）或解析成 RelativeStackPointer（对齐过的 SP 基址），就返回 true 由
// 调用方标 Incomplete。不再区分负基址：add(EntrySP,-64)+add(rcx*8,80) 这类
// 组合可能越界到栈实参区，必须保守拒绝。
// 当污点值本身无法解析成常量栈地址（addressForIntegerValue 为 nullopt 或
// RelativeStackPointer）且被 StoreInst 写入内存/任意寄存器（含 @RSP/@RBP）、
// 被 ReturnInst 返回、被原子指令消费，或被非 llvm.dbg.*/llvm.lifetime.* 的
// CallBase（含 notdec.partial_write.*）当实参消费时，同样返回 true 标
// Incomplete：动态栈布局或栈派生地址已脱离静态读集（如 `sub %sp, %dyn;
// store @RSP/@RBP`、`call helper(sp+idx)`）。已解析为常量 EntryStackPointer
// 或 NativeFrame 的普通值不触发这些分支，避免误伤正常函数。
// 队列超过预算仍未排空时同样返回 true；环路靠 visited 集合自然终止，不会把
// 循环诱导变量当成安全。
bool hasUnresolvedStackDerivedMemoryAccess(
    llvm::Function &function, const NativeStackAddressAnalysis &addresses,
    llvm::GlobalVariable *stackPointer, llvm::StringRef stackPointerName) {
  constexpr size_t MaxTaintNodes = 512;
  llvm::SmallVector<llvm::Value *, 32> worklist;
  llvm::SmallPtrSet<llvm::Value *, 32> visited;
  bool overflow = false;

  auto isStackPointerLoad = [&](const llvm::Value *value) {
    const auto *load = llvm::dyn_cast<llvm::LoadInst>(value);
    if (load == nullptr) {
      return false;
    }
    const llvm::Value *pointer = load->getPointerOperand()->stripPointerCasts();
    if (stackPointer != nullptr && pointer == stackPointer) {
      return true;
    }
    return !stackPointerName.empty() &&
           registerNameOf(pointer) == stackPointerName;
  };
  auto enqueue = [&](llvm::Value *value) {
    if (value == nullptr || llvm::isa<llvm::Constant>(value)) {
      return;
    }
    if (visited.insert(value).second) {
      worklist.push_back(value);
      if (visited.size() > MaxTaintNodes) {
        overflow = true;
      }
    }
  };
  auto isUnresolvedOrRelativeStackValue = [&](llvm::Value *value) {
    std::optional<NativeStackAddress> address =
        addresses.addressForIntegerValue(value);
    // inttoptr(EntrySP + c) 是常量栈地址的指针形态：addressForIntegerValue
    // 不递归 inttoptr，这里补一次 addressForPointer，避免把正常本地栈指针
    // 传给调用误判成未解析污点；动态下标 inttoptr 仍解析失败并保守拒绝。
    if (!address && value != nullptr && value->getType()->isPointerTy()) {
      address = addresses.addressForPointer(value);
    }
    return !address ||
           address->Kind == NativeStackAddressKind::RelativeStackPointer;
  };
  const unsigned pointerBits =
      stackPointer != nullptr && stackPointer->getValueType()->isIntegerTy()
          ? stackPointer->getValueType()->getIntegerBitWidth()
          : 64;
  // 只有地址宽度（指针或与 @RSP 同宽的整数）的值才可能是逃逸的栈地址；
  // 由 SP 运算派生出的标志位/布尔中间值（i8/i32 等）存入 @CF/@SF 或传给
  // 纯位运算 intrinsic 不是栈地址逃逸，不能据此误标 Incomplete。
  auto isAddressWidthValue = [&](llvm::Value *value) {
    if (value == nullptr) {
      return false;
    }
    if (value->getType()->isPointerTy()) {
      return true;
    }
    return value->getType()->isIntegerTy(pointerBits);
  };

  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (isStackPointerLoad(&inst)) {
      enqueue(&inst);
      continue;
    }
    std::optional<NativeStackAddress> address =
        addresses.addressForIntegerValue(&inst);
    if (address &&
        address->Kind == NativeStackAddressKind::RelativeStackPointer) {
      enqueue(&inst);
    }
  }
  if (overflow) {
    return true;
  }

  while (!worklist.empty()) {
    if (overflow || visited.size() > MaxTaintNodes) {
      return true;
    }
    llvm::Value *current = worklist.pop_back_val();
    const bool unresolvedOrRelative =
        isUnresolvedOrRelativeStackValue(current);
    for (llvm::User *user : current->users()) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        // LoadInst 只有指针操作数；current 是它的地址值。
        std::optional<NativeStackAddress> address =
            addresses.addressForPointer(load->getPointerOperand());
        if (!address ||
            address->Kind == NativeStackAddressKind::RelativeStackPointer) {
          return true;
        }
        continue;
      }
      if (unresolvedOrRelative && isAddressWidthValue(current)) {
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
          // 未解析/相对栈值存入内存或寄存器（包括 @RSP/@RBP/@RDI）都说明
          // 栈派生值已脱离静态读集。
          if (store->getValueOperand() == current) {
            return true;
          }
          continue;
        }
        if (llvm::isa<llvm::ReturnInst>(user) ||
            llvm::isa<llvm::AtomicRMWInst>(user) ||
            llvm::isa<llvm::AtomicCmpXchgInst>(user)) {
          return true;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
          const llvm::Function *callee = call->getCalledFunction();
          if (callee != nullptr &&
              (callee->getName().starts_with("llvm.dbg.") ||
               callee->getName().starts_with("llvm.lifetime."))) {
            continue;
          }
          // notdec.partial_write.* 也拒绝：动态栈值写进寄存器部分位时，
          // 无法证明不会影响栈地址。
          return true;
        }
      }
      if (llvm::isa<llvm::BinaryOperator>(user) ||
          llvm::isa<llvm::CastInst>(user) ||
          llvm::isa<llvm::PHINode>(user) ||
          llvm::isa<llvm::SelectInst>(user) ||
          llvm::isa<llvm::FreezeInst>(user) ||
          llvm::isa<llvm::GetElementPtrInst>(user) ||
          llvm::isa<llvm::IntToPtrInst>(user)) {
        enqueue(user);
      }
    }
  }
  return false;
}

// 整型形态 EntrySP + >= stackShift 的前向逃逸检查：收集所有
// addressForIntegerValue 解析为 EntryStackPointer 且偏移落在栈实参区的
// 指令作为种子，沿 SSA users() 穿透 BinaryOperator / CastInst / FreezeInst /
// PHINode / SelectInst（上限 256 节点，超过预算保守返回 true）。BinaryOperator
// 只有在结果明确解析回 EntryStackPointer 且 Offset < stackShift（例如尾声
// sub(add(EntrySP,8),8) 回到 EntrySP+0）或 NativeFrame 时才停止传播；其余
// 未解析二元运算（如 add(EntrySP+8, %idx)）继续入队追踪。遇到 ReturnInst、
// 写非 @RSP 目标的 StoreInst 值操作数（@RBP 不再豁免）、原子指令、除
// llvm.dbg.*/llvm.lifetime.* 与目标为 @RSP 的 partial_write 之外的 CallBase，
// 都视为逃逸。
bool integerEntryStackPointerEscapes(
    llvm::Function &function, const NativeStackAddressAnalysis &addresses,
    uint64_t stackShift, llvm::StringRef stackPointerName) {
  constexpr size_t MaxEscapeNodes = 256;
  auto isAllowedStackPointerRegister = [&](const llvm::Value *value) {
    if (value == nullptr || !isRegisterGlobal(value)) {
      return false;
    }
    const std::string name = registerNameOf(value);
    return !stackPointerName.empty() && name == stackPointerName;
  };
  const int64_t shift = static_cast<int64_t>(stackShift);
  llvm::SmallVector<llvm::Value *, 16> worklist;
  llvm::SmallPtrSet<llvm::Value *, 16> visited;
  bool overflow = false;
  auto enqueue = [&](llvm::Value *value) {
    if (value == nullptr || llvm::isa<llvm::Constant>(value)) {
      return;
    }
    if (visited.insert(value).second) {
      worklist.push_back(value);
      if (visited.size() > MaxEscapeNodes) {
        overflow = true;
      }
    }
  };

  for (llvm::Instruction &inst : llvm::instructions(function)) {
    std::optional<NativeStackAddress> address =
        addresses.addressForIntegerValue(&inst);
    if (address &&
        address->Kind == NativeStackAddressKind::EntryStackPointer &&
        address->Offset >= shift) {
      enqueue(&inst);
      if (overflow) {
        return true;
      }
    }
  }

  while (!worklist.empty()) {
    if (overflow || visited.size() > MaxEscapeNodes) {
      return true;
    }
    llvm::Value *current = worklist.pop_back_val();
    for (llvm::User *user : current->users()) {
      if (llvm::isa<llvm::ReturnInst>(user)) {
        return true;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getValueOperand() == current &&
            !isAllowedStackPointerRegister(store->getPointerOperand())) {
          return true;
        }
        continue;
      }
      if (llvm::isa<llvm::AtomicRMWInst>(user) ||
          llvm::isa<llvm::AtomicCmpXchgInst>(user)) {
        return true;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        const llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr &&
            (callee->getName().starts_with("llvm.dbg.") ||
             callee->getName().starts_with("llvm.lifetime."))) {
          continue;
        }
        if (std::optional<NativeRegisterPartialWriteInfo> partial =
                parseNativeRegisterPartialWrite(*call)) {
          if (isAllowedStackPointerRegister(partial->Global)) {
            continue;
          }
        }
        return true;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
        bool resolvedSafe = false;
        if (std::optional<NativeStackAddress> address =
                addresses.addressForIntegerValue(binary)) {
          resolvedSafe =
              address->Kind == NativeStackAddressKind::NativeFrame ||
              (address->Kind == NativeStackAddressKind::EntryStackPointer &&
               address->Offset < shift);
        }
        if (!resolvedSafe) {
          enqueue(user);
        }
        continue;
      }
      if (llvm::isa<llvm::CastInst>(user) ||
          llvm::isa<llvm::FreezeInst>(user) ||
          llvm::isa<llvm::PHINode>(user) ||
          llvm::isa<llvm::SelectInst>(user)) {
        enqueue(user);
      }
    }
  }
  return false;
}

CalleeStackInfo computeCalleeStackInfo(llvm::Function &function,
                                       llvm::GlobalVariable *stackPointer,
                                       llvm::StringRef stackPointerName,
                                       uint64_t stackShift,
                                       const llvm::DataLayout &layout,
                                       const NativeStackPadSlotOptions &options) {
  CalleeStackInfo info;
  if (function.isDeclaration()) {
    return info;
  }
  NativeStackAddressAnalysis addresses(function, stackPointer, stackPointerName);
  if (function.isVarArg() || function.hasMetadata("notdec.vararg") ||
      isPreFrameSysVVarArgFunction(function, addresses)) {
    info.Variadic = true;
    return info;
  }
  uint64_t extent = 0;
  bool sawStackInput = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    std::optional<NativeStackAddress> address =
        addresses.addressForPointer(load->getPointerOperand());
    if (!address) {
      continue;
    }
    if (address->Kind == NativeStackAddressKind::RelativeStackPointer) {
      // 对齐过的 SP 基址与 entry_sp 的换算未知，静态读集无法证明上界。
      info.Incomplete = true;
      continue;
    }
    if (address->Kind != NativeStackAddressKind::EntryStackPointer) {
      continue;
    }
    std::optional<uint64_t> loadBytesValue =
        fixedStoreBytes(layout, load->getType());
    if (!loadBytesValue) {
      info.Incomplete = true;
      continue;
    }
    const uint64_t size = *loadBytesValue;
    if (size == 0) {
      continue;
    }
    if (size >
        static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      info.Incomplete = true;
      continue;
    }
    const int64_t loadSize = static_cast<int64_t>(size);
    if (address->Offset >
        std::numeric_limits<int64_t>::max() - loadSize) {
      info.Incomplete = true;
      continue;
    }
    const int64_t loadEnd = address->Offset + loadSize;
    if (stackShift >
        static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      info.Incomplete = true;
      continue;
    }
    const int64_t shift = static_cast<int64_t>(stackShift);
    if (loadEnd <= shift) {
      continue;
    }
    sawStackInput = true;
    // 宽 load 可能从低于 stackShift 的起始偏移跨进栈实参区；按访问区间
    // 与 [stackShift, +inf) 的重叠计算，而不是只看起始 Offset。
    uint64_t end = static_cast<uint64_t>(loadEnd - shift);
    end = llvm::alignTo(end, 8);
    extent = std::max(extent, end);
  }
  // 栈参数地址被取走（&arg 传给别的函数、存进内存）时，静态读集不完备。
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *cast = llvm::dyn_cast<llvm::IntToPtrInst>(&inst);
    if (cast == nullptr) {
      continue;
    }
    std::optional<NativeStackAddress> address =
        addresses.addressForPointer(cast);
    if (!address || address->Kind != NativeStackAddressKind::EntryStackPointer ||
        address->Offset < static_cast<int64_t>(stackShift)) {
      continue;
    }
    for (llvm::User *user : cast->users()) {
      auto *memory = llvm::dyn_cast<llvm::Instruction>(user);
      bool direct =
          memory != nullptr &&
          ((llvm::isa<llvm::LoadInst>(memory) && memory->getOperand(0) == cast) ||
           (llvm::isa<llvm::StoreInst>(memory) &&
            memory->getOperand(1) == cast));
      if (!direct) {
        info.Escaped = true;
        return info;
      }
    }
  }
  // 整型形态的 EntrySP + >= stackShift 逃逸：沿 SSA users() 穿透
  // BinaryOperator/Cast/Freeze/PHI/Select，检查 ReturnInst、写本地槽/
  // 非 @RSP 寄存器的 StoreInst、原子指令以及对非豁免 helper 的调用实参。
  if (integerEntryStackPointerEscapes(function, addresses, stackShift,
                                      stackPointerName)) {
    info.Escaped = true;
    return info;
  }
  // 基于 @RSP 的动态/下标读：常偏移已由上面静态读集覆盖，这里用函数级
  // 前向 @RSP 污点传播拦截无法解析成常量栈偏移、或解析为对齐过的
  // RelativeStackPointer 的栈派生访存（如 [rsp + rcx*8 + 16]）。
  const char *traceInfo = getenv("NOTDEC_TRACE_PAD_INFO");
  if (hasUnresolvedStackDerivedMemoryAccess(function, addresses, stackPointer,
                                            stackPointerName)) {
    info.Incomplete = true;
    if (traceInfo != nullptr) {
      llvm::errs() << "PADINFO incomplete fn=" << function.getName()
                   << " dynamic-rsp-load\n";
    }
    return info;
  }
  // phase 0 之后还剩 load @RBP 被当内存指针使用，说明这条 RBP 读没有被证明
  // 是帧基址。但 phase 0 折不动不等于它就是栈基址：-fomit-frame-pointer 下
  // 编译器常拿 RBP 当普通指针寄存器（`mov rbp,rdi; mov rsi,[rbp+0x60]`），
  // 或者存一个本地地址（`lea rbp,[rsp+0x10]`，偏移在 entry_sp 以下）。
  // 只有"某个到达定义可能 entry_sp 派生、且累积偏移能越过 stackShift"时，
  // D 才真的不完整。
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    if (registerNameOf(load->getPointerOperand()) != "RBP") {
      continue;
    }
    llvm::SmallPtrSet<llvm::Value *, 16> seen;
    MemoryAccessProbe probe;
    probeMemoryAccessOffset(load, seen, 0, 0, probe);
    if (!probe.Found) {
      continue;
    }
    RbpReachingValues reaching;
    collectRbpReachingValues(*load, reaching);
    bool dangerous = false;
    if (reaching.Unresolved ||
        (reaching.Values.empty() && !reaching.ReachedEntry)) {
      // 到达定义看不全：退回函数级的全部 RBP 写，能证明安全就继续。
      std::vector<RbpReachingValue> writes;
      bool overflow = false;
      collectAllRbpWrites(function, writes, overflow);
      if (overflow) {
        dangerous = true;
      }
      for (const RbpReachingValue &value : writes) {
        if (!dangerous &&
            rbpValueReachesStackArguments(value, addresses, probe, stackShift)) {
          dangerous = true;
        }
      }
      if (!dangerous) {
        continue;
      }
      reaching.Values = std::move(writes);
      reaching.Unresolved = true;
    }
    for (const RbpReachingValue &value : reaching.Values) {
      if (!dangerous &&
          rbpValueReachesStackArguments(value, addresses, probe, stackShift)) {
        dangerous = true;
      }
    }
    if (!dangerous) {
      continue;
    }
    info.Incomplete = true;
    if (traceInfo != nullptr) {
      llvm::errs() << "PADINFO incomplete fn=" << function.getName()
                   << " rbp_load=" << load->getParent()->getName()
                   << " delta=" << (probe.Unbounded ? -1 : probe.outreach())
                   << " unbounded=" << (probe.Unbounded ? 1 : 0)
                   << " bases=" << reaching.Values.size()
                   << " unresolved=" << (reaching.Unresolved ? 1 : 0)
                   << " reached_entry=" << (reaching.ReachedEntry ? 1 : 0)
                   << "\n";
      for (const RbpReachingValue &value : reaching.Values) {
        llvm::errs() << "PADINFO   base=";
        if (value.KillsStackPointer) {
          llvm::errs() << "zeroed-high-half\n";
          continue;
        }
        if (value.Value == nullptr) {
          llvm::errs() << "partial-write\n";
          continue;
        }
        std::string detail;
        llvm::raw_string_ostream stream(detail);
        value.Value->printAsOperand(stream, false);
        stream.flush();
        llvm::errs() << detail;
        if (std::optional<NativeStackAddress> resolved =
                addresses.addressForIntegerValue(value.Value)) {
          llvm::errs() << " kind=" << static_cast<int>(resolved->Kind)
                       << " off=" << resolved->Offset;
        } else {
          llvm::errs() << " kind=opaque";
        }
        llvm::errs() << "\n";
      }
    }
    return info;
  }

  // 纯尾调用（控制转移）目标：本函数没有调整过栈帧就跳过去，callee 看到的
  // 栈实参位置与本函数完全相同。这里先记下目标，传递闭包在调用方做。
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr || !call->isTailCall() ||
        isLifterHelperCall(*call)) {
      continue;
    }
    llvm::Function *callee = call->getCalledFunction();
    if (callee == nullptr) {
      // 间接尾调用：目标读哪些栈实参无法静态确定。
      info.Incomplete = true;
      continue;
    }
    if (callee->isDeclaration()) {
      // 外部尾调用：只有已知非变参且固定栈字节数可精确计算的原型才能
      // 证明上界；否则保守标 Incomplete。
      const NativeExternalPrototype *proto =
          lookupPadExternalPrototype(options, callee->getName());
      std::optional<uint64_t> externalBytes;
      if (proto != nullptr) {
        externalBytes = externalPrototypeFixedStackBytesForPad(*proto);
      }
      if (!externalBytes) {
        info.Incomplete = true;
        continue;
      }
      std::optional<NativeStackAddress> sp =
          addresses.stackPointerBefore(*call);
      if (!sp || sp->Kind != NativeStackAddressKind::EntryStackPointer ||
          sp->Offset < 0) {
        info.Incomplete = true;
        continue;
      }
      const uint64_t offset = static_cast<uint64_t>(sp->Offset);
      if (*externalBytes >
          std::numeric_limits<uint64_t>::max() - offset) {
        info.Incomplete = true;
        continue;
      }
      extent = std::max(extent, *externalBytes + offset);
      continue;
    }
    if (callee == &function) {
      // 自递归尾调用只有栈帧零偏移时保持同一组栈实参坐标。
      std::optional<NativeStackAddress> sp =
          addresses.stackPointerBefore(*call);
      if (!sp || sp->Kind != NativeStackAddressKind::EntryStackPointer ||
          sp->Offset != 0) {
        info.Incomplete = true;
      }
      continue;
    }
    std::optional<NativeStackAddress> sp = addresses.stackPointerBefore(*call);
    if (!sp || sp->Kind != NativeStackAddressKind::EntryStackPointer) {
      // 尾跳点的 SP 不明：目标读哪些栈槽无法换算。
      info.Incomplete = true;
      continue;
    }
    info.TailTargets.emplace_back(callee, sp->Offset);
  }
  (void)sawStackInput;
  // 栈平衡摘要：所有可达 ReturnInst 处 SP 都必须精确回到
  // EntryStackPointer + 0，且至少存在一条可达 ReturnInst。
  {
    bool hasReturn = false;
    bool balanced = true;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visited;
    llvm::SmallVector<llvm::BasicBlock *, 16> work;
    work.push_back(&function.getEntryBlock());
    while (!work.empty()) {
      llvm::BasicBlock *block = work.pop_back_val();
      if (block == nullptr || !visited.insert(block).second) {
        continue;
      }
      for (llvm::Instruction &inst : *block) {
        if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
          hasReturn = true;
          std::optional<NativeStackAddress> sp =
              addresses.stackPointerBefore(*ret);
          if (!sp || sp->Kind != NativeStackAddressKind::EntryStackPointer ||
              sp->Offset != 0) {
            balanced = false;
            break;
          }
        }
        if (inst.isTerminator()) {
          for (unsigned successor = 0;
               successor < inst.getNumSuccessors(); ++successor) {
            work.push_back(inst.getSuccessor(successor));
          }
        }
      }
      if (!balanced) {
        break;
      }
    }
    info.StackBalanced = hasReturn && balanced;
  }
  info.Known = true;
  info.Bytes = extent;
  info.ExactUpperBound =
      info.Known && !info.Variadic && !info.Escaped && !info.Incomplete;
  return info;
}

// ---------------------------------------------------------------------------
// 单个函数
// ---------------------------------------------------------------------------

class FunctionProcessor {
public:
  FunctionProcessor(llvm::Function &function, llvm::GlobalVariable *stackPointer,
                    llvm::StringRef stackPointerName,
                    const NativeAbiSpec &abi,
                    const std::map<const llvm::Function *, CalleeStackInfo>
                        &calleeInfo,
                    const std::map<const llvm::Function *, CalleeClobberInfo>
                        &clobberInfo,
                    const NativeStackPadSlotOptions &options,
                    NativeStackPadSlotSummary &summary)
      : F(function), SP(stackPointer), SPName(stackPointerName), Abi(abi),
        CalleeInfo(calleeInfo), ClobberInfo(clobberInfo), Options(options),
        Summary(summary),
        Addresses(function, stackPointer, stackPointerName),
        Layout(function.getParent()->getDataLayout()) {
    if (const char *trace = getenv("NOTDEC_TRACE_PAD")) {
      TraceFunction = trace;
    }
  }

  void run() {
    collectSlotFacts();
    collectReclaimCandidates();
    identifyCallsitePads();
    identifyProloguePad();
    Summary.PadPushesFound += CallsitePadPushes.size();
    // 不安全的序言补位必须在 decideReclaims() 之前撤销：否则
    // isProloguePadEpilogueReclaim() 可能把异寄存器尾声 pop 标成 Rewrite，
    // 随后 push 被撤销却留下孤立的 pop 删除，破坏成对不变量。
    unmarkUnsafeProloguePadPush();
    // 先定 PendingReclaims 并做成对定点，再跑 fp80/clobber 块内识别：
    // isDeadPadReclaim 需要稳定的 PopRecord.Rewrite（经 PopRecordByLoad
    // 复用）；后跑的识别也不会反过来干扰成对定点。
    decideReclaims();
    applyPairFixpoint();
    identifyFp80DoublePushPads();
    identifyClobberedCallsitePads();
    if (Options.Rewrite) {
      applyRewrites();
    }
  }

private:
  struct PushRecord {
    llvm::StoreInst *Store = nullptr;
    SlotKey Key;
    int64_t Offset = 0;
    // 空串表示值不是 load @REG（例如 push 常量）；补位判定不看这个字段。
    std::string Register;
  };

  struct PopRecord {
    llvm::LoadInst *Load = nullptr;
    llvm::StoreInst *RegisterStore = nullptr;
    SlotKey Key;
    std::string Register;
    int64_t Offset = 0;
    // 这个 pop 的到达定义。keep 的 pop 用它和补位 push 做成对定点。
    std::vector<llvm::StoreInst *> Defs;
    bool Rewrite = false;
    bool Unresolved = false;
    // 某些路径走到更早的 call 才停：定义集不完整，但已知定义仍然可用。
    bool Blocked = false;
  };

  struct SlotDefs {
    std::vector<llvm::StoreInst *> Stores;
    // 未知 SP 或超出上限：不能证明定义集完整。
    bool Unresolved = false;
    // 某条路径走到了更早的真实 call 还没见到定义：这条路径属于上一个区域，
    // 没有本区域的 store 可删；对 pop 侧则意味着可能读的是更早的 push。
    bool BlockedByCall = false;
  };

  struct ReachingCalls {
    std::vector<llvm::CallBase *> Calls;
    bool Unresolved = false;
  };

  void example(llvm::StringRef kind, llvm::StringRef detail) {
    if (!Options.PrintExamples || Summary.ExamplesPrinted >= Options.MaxExamples) {
      return;
    }
    ++Summary.ExamplesPrinted;
    llvm::errs() << kind << " fn=" << F.getName() << " " << detail << "\n";
  }

  // -------------------------------------------------------------------------
  // 收集 push / pop 形态
  // -------------------------------------------------------------------------

  void collectSlotFacts() {
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->isVolatile() || store->isAtomic()) {
          ++Summary.SkippedVolatile;
          continue;
        }
        // push 是 8 字节写栈顶。补位槽的值是 don't care，形态不能要求
        // 它必须来自 load @REG：常量、指针、任意值都可能是补位 push。
        std::optional<uint64_t> storedBytes =
            fixedStoreBytes(Layout, store->getValueOperand()->getType());
        if (!storedBytes || *storedBytes != 8) {
          continue;
        }
        std::optional<SlotAccess> access =
            slotAccessAtStackTop(*store, store->getPointerOperand(), Addresses);
        if (!access) {
          continue;
        }
        ++Summary.StackPushesSeen;
        PushRecord record;
        record.Store = store;
        record.Key = access->Key;
        record.Offset = access->Address.Offset;
        auto *value = llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
        if (value != nullptr && !value->isVolatile() && !value->isAtomic() &&
            isRegisterGlobal(value->getPointerOperand())) {
          ++Summary.RegisterPushesSeen;
          record.Register = registerNameOf(value->getPointerOperand());
        }
        PushRecordByStore[store] = record;
        PushesBySlot[access->Key].push_back(store);
      }
    }
    collectPrologueSaveSlots();
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr || load->isVolatile() || load->isAtomic()) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          Addresses.addressForPointer(load->getPointerOperand());
      if (address) {
        LoadsBySlot[slotKey(*address)].push_back(load);
      }
    }
  }

  // 序言的 callee-saved 保存槽一定会在尾声读回来，永远不当回收/补位处理。
  // 这是真实 save/restore 的豁免，不是补位判定的一部分。
  void collectPrologueSaveSlots() {
    if (F.empty() || CalleeSaved.empty()) {
      return;
    }
    for (llvm::Instruction &inst : F.getEntryBlock()) {
      if (llvm::isa<llvm::CallBase>(inst)) {
        break;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      if (store->isVolatile() || store->isAtomic()) {
        return;
      }
      if (isRegisterGlobal(store->getPointerOperand()) &&
          registerNameOf(store->getPointerOperand()) == SPName) {
        std::optional<int64_t> delta = spDeltaOfStore(store);
        if (delta && *delta != -8) {
          break;
        }
        continue;
      }
      auto found = PushRecordByStore.find(store);
      if (found == PushRecordByStore.end() || found->second.Register.empty()) {
        continue;
      }
      if (CalleeSaved.count(found->second.Register) == 0) {
        continue;
      }
      PrologueSaveSlots.insert(found->second.Key);
    }
  }

  std::optional<int64_t> spDeltaOfStore(llvm::StoreInst *store) {
    llvm::BasicBlock *block = store->getParent();
    if (block == nullptr) {
      return std::nullopt;
    }
    std::optional<NativeStackAddress> after =
        Addresses.stackPointerBefore(*store);
    if (!after) {
      return std::nullopt;
    }
    for (auto it = store->getIterator(); it != block->begin();) {
      --it;
      auto *previous = llvm::dyn_cast<llvm::StoreInst>(&*it);
      if (previous == nullptr ||
          !isRegisterGlobal(previous->getPointerOperand()) ||
          registerNameOf(previous->getPointerOperand()) != SPName) {
        continue;
      }
      std::optional<NativeStackAddress> before =
          Addresses.stackPointerBefore(*previous);
      if (!before || before->Kind != after->Kind ||
          before->Base != after->Base) {
        return std::nullopt;
      }
      const __int128 delta =
          static_cast<__int128>(after->Offset) -
          static_cast<__int128>(before->Offset);
      if (delta < static_cast<__int128>(std::numeric_limits<int64_t>::min()) ||
          delta > static_cast<__int128>(std::numeric_limits<int64_t>::max())) {
        return std::nullopt;
      }
      return static_cast<int64_t>(delta);
    }
    return std::nullopt;
  }

  // 序言补位：callee-saved 保存之后、帧分配之前的一条 -8 register push。
  // 没有 callee-saved 保存时不判：那种 push 更可能是 shrink-wrapped 的真
  // spill，宁可漏掉也不能把真实 save/restore 拆成半对。
  void identifyProloguePad() {
    if (F.empty() || CalleeSaved.empty()) {
      return;
    }
    bool sawCalleeSavedSave = false;
    for (llvm::Instruction &inst : F.getEntryBlock()) {
      // 原子操作/栅栏表示序言 push 序列已经结束，不能再把后续 push 当补位。
      if (llvm::isa<llvm::AtomicRMWInst>(&inst) ||
          llvm::isa<llvm::AtomicCmpXchgInst>(&inst) ||
          llvm::isa<llvm::FenceInst>(&inst)) {
        return;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        // memcpy/memset/memmove 是真实内存写，必须结束序言区，不能因
        // llvm.* 前缀被当成 lifter helper 跳过。
        if (llvm::isa<llvm::MemIntrinsic>(call)) {
          return;
        }
        // notdec.partial_write.* 写 @RSP 改变栈指针布局，同样结束序言区。
        if (isRegisterPartialWriteToSP(*call)) {
          return;
        }
        // notdec.*/llvm.* helper 不会截断序言；真实调用才表示序言区结束。
        if (!isLifterHelper(*call)) {
          return;
        }
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        // volatile/atomic load 可能观察并发或设备状态，序言区到此结束。
        if (load->isVolatile() || load->isAtomic()) {
          return;
        }
        continue;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      if (isRegisterGlobal(store->getPointerOperand()) &&
          registerNameOf(store->getPointerOperand()) == SPName) {
        std::optional<NativeStackAddress> before =
            Addresses.stackPointerBefore(*store);
        std::optional<NativeStackAddress> after =
            Addresses.addressForIntegerValue(store->getValueOperand());
        if (!before || !after || before->Kind != after->Kind ||
            before->Base != after->Base) {
          // 帧分配开始，序言 push 区结束。
          return;
        }
        const __int128 delta =
            static_cast<__int128>(after->Offset) -
            static_cast<__int128>(before->Offset);
        if (delta != -8) {
          // 帧分配开始，序言 push 区结束。
          return;
        }
        // 只有紧跟一条同偏移的 push 槽写入（PushRecordByStore）时，
        // 这次 -8 的 @RSP 更新才是 push 的配对 SP 递减；独立的
        // `sub $8, %rsp` 帧分配没有配对 push store，序言 push 区到此结束。
        const SlotKey afterKey = slotKey(*after);
        bool pairedPush = false;
        for (llvm::Instruction *next = store->getNextNode(); next != nullptr;
             next = next->getNextNode()) {
          if (next->isTerminator()) {
            break;
          }
          if (llvm::isa<llvm::AtomicRMWInst>(next) ||
              llvm::isa<llvm::AtomicCmpXchgInst>(next) ||
              llvm::isa<llvm::FenceInst>(next)) {
            break;
          }
          if (llvm::isa<llvm::MemIntrinsic>(next)) {
            break;
          }
          if (auto *nextCall = llvm::dyn_cast<llvm::CallBase>(next)) {
            if (isRegisterPartialWriteToSP(*nextCall)) {
              break;
            }
            if (!isLifterHelper(*nextCall)) {
              break;
            }
            continue;
          }
          if (auto *nextLoad = llvm::dyn_cast<llvm::LoadInst>(next)) {
            if (nextLoad->isVolatile() || nextLoad->isAtomic()) {
              break;
            }
            continue;
          }
          auto *nextStore = llvm::dyn_cast<llvm::StoreInst>(next);
          if (nextStore == nullptr) {
            continue;
          }
          if (nextStore->isVolatile() || nextStore->isAtomic()) {
            break;
          }
          if (isRegisterGlobal(nextStore->getPointerOperand()) &&
              registerNameOf(nextStore->getPointerOperand()) == SPName) {
            break;
          }
          auto push = PushRecordByStore.find(nextStore);
          if (push != PushRecordByStore.end() &&
              push->second.Key == afterKey &&
              !push->second.Register.empty()) {
            pairedPush = true;
            break;
          }
        }
        if (!pairedPush) {
          return;
        }
        continue;
      }
      auto found = PushRecordByStore.find(store);
      if (found == PushRecordByStore.end()) {
        // 非寄存器全局且不是栈顶 push 槽写入：函数体普通内存写已开始。
        if (!isRegisterGlobal(store->getPointerOperand())) {
          return;
        }
        // 寄存器间 mov（如 mov %rsp,%rbp / mov %rdi,%rbx）不截断序言。
        continue;
      }
      if (found->second.Register.empty()) {
        // push 立即数等非寄存器 push 是真实传出栈实参，不是 -8 寄存器补位。
        return;
      }
      if (CalleeSaved.count(found->second.Register) != 0) {
        sawCalleeSavedSave = true;
        continue;
      }
      if (!sawCalleeSavedSave) {
        continue;
      }
      auto address = Addresses.addressForPointer(store->getPointerOperand());
      if (!address) {
        continue;
      }
      ProloguePadPush = store;
      PadPushSet.insert(store);
      ++Summary.ProloguePadsFound;
      example("PROLOGUE_PAD", "off=" + std::to_string(address->Offset) +
                                  " reg=" + found->second.Register);
      return;
    }
  }

  // -------------------------------------------------------------------------
  // 到达定义
  // -------------------------------------------------------------------------

  bool isLifterHelper(const llvm::CallBase &call) {
    const llvm::Function *callee = call.getCalledFunction();
    if (callee == nullptr) {
      return false;
    }
    llvm::StringRef name = callee->getName();
    return name.starts_with("notdec.") || name.starts_with("llvm.");
  }

  bool isRegisterPartialWriteToSP(const llvm::CallBase &call) {
    std::optional<NativeRegisterPartialWriteInfo> partial =
        parseNativeRegisterPartialWrite(call);
    return partial.has_value() && partial->Global != nullptr &&
           registerNameOf(partial->Global) == SPName;
  }

  std::optional<NativeStackAddress>
  stackPointerAtBlockEntry(llvm::BasicBlock &block) {
    for (llvm::Instruction &inst : block) {
      if (llvm::isa<llvm::PHINode>(&inst)) {
        continue;
      }
      return Addresses.stackPointerBefore(inst);
    }
    return std::nullopt;
  }

  // 从 before 沿 CFG 反向找 target 槽的到达定义：每个路径遇到第一笔写就停。
  // 真实 call 表示“这个区域已经结束/还没建立”，SP 未知或超出上限表示不能
  // 证明定义集完整；两者都让调用方整体放弃，而不是猜一个定义。
  SlotDefs collectDefs(const NativeStackAddress &target,
                       llvm::Instruction &before) {
    SlotDefs result;
    struct WorkItem {
      llvm::BasicBlock *Block = nullptr;
      llvm::Instruction *Stop = nullptr;
    };
    std::vector<WorkItem> work;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visited;
    work.push_back({before.getParent(), &before});
    constexpr size_t MaxBlocks = 64;
    constexpr size_t MaxInstructions = 16384;
    size_t scanned = 0;
    while (!work.empty()) {
      WorkItem item = work.back();
      work.pop_back();
      if (item.Block == nullptr || !visited.insert(item.Block).second) {
        continue;
      }
      if (visited.size() > MaxBlocks) {
        result.Unresolved = true;
        break;
      }
      bool pathStopped = false;
      llvm::Instruction *inst =
          item.Stop ? item.Stop->getPrevNode() : item.Block->getTerminator();
      for (; inst != nullptr; inst = inst->getPrevNode()) {
        if (++scanned > MaxInstructions) {
          result.Unresolved = true;
          pathStopped = true;
          break;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
          if (!isLifterHelper(*call)) {
            result.BlockedByCall = true;
            pathStopped = true;
            break;
          }
          continue;
        }
        auto *store = llvm::dyn_cast<llvm::StoreInst>(inst);
        if (store == nullptr) {
          continue;
        }
        std::optional<NativeStackAddress> address =
            Addresses.addressForPointer(store->getPointerOperand());
        if (address && *address == target) {
          result.Stores.push_back(store);
          pathStopped = true;
          break;
        }
      }
      if (pathStopped) {
        continue;
      }
      if (!stackPointerAtBlockEntry(*item.Block)) {
        result.Unresolved = true;
        continue;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(item.Block)) {
        work.push_back({predecessor, nullptr});
      }
    }
    return result;
  }

  SlotDefs defsAt(llvm::CallBase *call, const SlotKey &key) {
    auto cacheKey = std::make_pair(call, key);
    auto found = DefsCache.find(cacheKey);
    if (found != DefsCache.end()) {
      return found->second;
    }
    SlotDefs result = collectDefs(addressFromKey(key), *call);
    DefsCache.emplace(cacheKey, result);
    return result;
  }

  // 从 pop 反向找它紧邻的 call。遇到 push 就停：那说明 pop 读的是本条
  // push 的 save/restore，而不是某个调用点的 outgoing 区回收。遇到 call
  // 也停：再往前是更早的区域。
  ReachingCalls collectReachingCalls(llvm::LoadInst &load) {
    ReachingCalls result;
    std::vector<llvm::BasicBlock *> work;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visited;
    work.push_back(load.getParent());
    constexpr size_t MaxBlocks = 64;
    while (!work.empty()) {
      llvm::BasicBlock *block = work.back();
      work.pop_back();
      if (block == nullptr || !visited.insert(block).second) {
        continue;
      }
      if (visited.size() > MaxBlocks) {
        result.Unresolved = true;
        break;
      }
      bool pathStopped = false;
      llvm::Instruction *inst = (block == load.getParent())
                                    ? load.getPrevNode()
                                    : block->getTerminator();
      for (; inst != nullptr; inst = inst->getPrevNode()) {
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
          if (!isLifterHelper(*call)) {
            result.Calls.push_back(call);
            pathStopped = true;
            break;
          }
          continue;
        }
        auto *store = llvm::dyn_cast<llvm::StoreInst>(inst);
        if (store != nullptr && PushRecordByStore.count(store) != 0) {
          pathStopped = true;
          break;
        }
      }
      if (pathStopped) {
        continue;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
        work.push_back(predecessor);
      }
    }
    return result;
  }

  // load @REG 是否在任意一条到达路径上存在本函数内的 live 定义（store /
  // partial_write 或真实调用写 live 返回值）：存在就返回 true（补位槽承载
  // live 值，必须保守拒绝改写）；只有所有反向到达路径都终止于 don't-care
  // （标准外部调用 clobber，或入口未定义寄存器）时才返回 false。
  // 真实调用处理：
  //   - 间接调用/内联汇编/非标准 ABI stub 可能写任意寄存器（含 callee-saved），
  //     一律保守返回 true；
  //   - callee-saved 寄存器被标准内部/外部调用保留，穿过调用继续向前找更早
  //     的 live 定义；
  //   - 模块内定义的内部 callee 消费 ClobberInfo 摘要：Preserves 位表示
  //     调用保留该寄存器（尊重 GCC -fipa-ra，继续穿过调用回溯）；该寄存器
  //     在 MustExternalClobber 中（且是 clobberEligible 的非输出
  //     caller-saved 寄存器或 RDX）表示所有返回路径都经外部调用 clobber，
  //     本路径为 don't-care；仅有 MayExternalClobber、callee 本地写该寄存器、
  //     非输出返回寄存器 RAX 等一律保守当 live；
  //   - 外部声明调用先看 Options.CallsiteHints：hint->Returns 钉住 reg（或非空
  //     且无法证明不含 reg）时当 live；否则 clobberEligible 的非输出
  //     caller-saved 寄存器、已知 noreturn 调用、仅对 8 个
  //     ClobberCandidateRegisters（clobberRegisterIndex >= 0，不含 RAX）生效
  //     的 externalCallClobbersRegister、以及已知 void/noreturn 外部原型或
  //     空 Returns/NoReturn hint 视为 don't-care；RAX 只能由 noreturn /
  //     已知 void 原型 / hint 声明 void 或 noreturn 判为 don't-care。
  // 到达入口块时，只有 reg 不是 SPName、不是 callee-saved、也不是 ABI 输入
  // 寄存器（Abi.Inputs）时入口值才必未定义（don't-care）；ABI 入参寄存器可能
  // 承载调用者传入的真实栈参数，保守返回 true。搜索超限或成环时保守返回 true。
  bool registerLoadHasReachingDefinition(llvm::LoadInst &load,
                                         llvm::StringRef reg) {
    struct WorkItem {
      llvm::BasicBlock *Block = nullptr;
      llvm::Instruction *Stop = nullptr;
      bool FullBlock = false;
    };
    std::vector<WorkItem> work{{load.getParent(), load.getPrevNode(), false}};
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visited;
    constexpr size_t MaxBlocks = 256;
    constexpr size_t MaxInstructions = 16384;
    size_t scanned = 0;
    bool sawDontCare = false;
    const bool calleeSaved = CalleeSaved.count(reg.str()) != 0;
    const bool clobberEligible = isClobberEligibleRegister(reg);
    const int regIndex = clobberRegisterIndex(reg);
    const uint8_t regBit =
        regIndex >= 0 ? static_cast<uint8_t>(1u << regIndex) : uint8_t(0);
    bool isAbiInput = false;
    for (const NativeAbiParamEntry &input : Abi.Inputs) {
      if (input.Storage.Kind == NativeAbiStorageKind::Register &&
          llvm::StringRef(input.Storage.Name) == reg) {
        isAbiInput = true;
        break;
      }
    }
    while (!work.empty()) {
      WorkItem item = work.back();
      work.pop_back();
      if (item.Block == nullptr) {
        return true;
      }
      // 只有完整块扫描登记 visited：含 load 的起始块前缀扫描不登记，
      // 自环回边还要从 terminator 扫到块首（含 load 之后的后缀）。
      if (item.FullBlock && !visited.insert(item.Block).second) {
        continue;
      }
      if (visited.size() > MaxBlocks) {
        return true;
      }
      bool stopped = false;
      llvm::Instruction *inst =
          item.FullBlock ? item.Block->getTerminator() : item.Stop;
      for (; inst != nullptr; inst = inst->getPrevNode()) {
        if (++scanned > MaxInstructions) {
          return true;
        }
        if (instructionWritesRegister(*inst, reg)) {
          return true;
        }
        auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
        if (call == nullptr || isLifterHelper(*call)) {
          continue;
        }
        if (call->isInlineAsm()) {
          // 内联汇编可能写任意寄存器（含 callee-saved），保守当 live 定义。
          return true;
        }
        const llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          // 间接调用可能写任意寄存器（含 callee-saved），保守当 live 定义。
          return true;
        }
        if (isNonStandardAbiStubName(callee->getName())) {
          // 非标准 ABI stub 可能写任意寄存器（含 callee-saved），保守当 live。
          return true;
        }
        if (calleeSaved) {
          // 标准调用按 ABI 保留 callee-saved 寄存器，穿过它继续找更早定义。
          continue;
        }
        if (!callee->isDeclaration()) {
          // 模块内定义的内部 callee：用 ClobberInfo 摘要，尊重 -fipa-ra
          // （Preserves 位表示调用后寄存器仍保留调用前值）。
          auto found = ClobberInfo.find(callee);
          if (found == ClobberInfo.end() || regIndex < 0) {
            // 无摘要，或 reg 不在 8 寄存器摘要内（例如 ABI 返回寄存器 RAX）：
            // 保守当 live 定义。
            return true;
          }
          const CalleeClobberInfo &info = found->second;
          if ((info.Preserves & regBit) != 0) {
            // 内部 callee 保留该寄存器（例如 -fipa-ra 叶子函数），继续往前找。
            continue;
          }
          if ((info.MustExternalClobber & regBit) != 0 &&
              (clobberEligible || reg == "RDX")) {
            // 内部 callee 在所有返回路径上都经外部调用 clobber 该非输出寄存器
            //（或 RDX 且外部原型已保证不含 128 位返回）：本路径终止为
            // don't-care，继续看其它路径是否还有真实 live 定义。
            sawDontCare = true;
            stopped = true;
            break;
          }
          // callee 本地写了 reg，或仅有 MayExternalClobber（并非所有返回路径
          // 都 clobber，可能保留早前的 live 定义）：保守当 live。
          return true;
        }
        // 外部声明调用：先尊重调用点 hint 的 returns 钉死信息。
        const NativeCallsiteHint *hint =
            findNativeCallsiteHint(*call, Options.CallsiteHints);
        bool hintPinsReg = false;
        bool hintKnownVoidOrNoReturn = false;
        if (hint != nullptr) {
          if (hint->Returns.has_value()) {
            if (hint->Returns->empty()) {
              hintKnownVoidOrNoReturn = true;
            } else {
              for (const NativeRegisterSlotSpec &spec : *hint->Returns) {
                if (registerSpecCouldMatchRegister(spec, reg)) {
                  hintPinsReg = true;
                  break;
                }
              }
            }
          }
          if (hint->NoReturn == true) {
            hintKnownVoidOrNoReturn = true;
          }
        }
        if (hintPinsReg) {
          // 调用点 hint 把 reg 钉为返回槽：读到的是调用返回的 live 值。
          return true;
        }
        if (clobberEligible) {
          // 非输出 caller-saved 寄存器被标准外部调用 clobber 成 don't-care
          //（未被 hint->Returns 钉为返回槽）。
          sawDontCare = true;
          stopped = true;
          break;
        }
        const NativeExternalPrototype *proto =
            lookupPadExternalPrototype(Options, callee->getName());
        const bool knownVoidOrNoReturnProto =
            proto != nullptr &&
            (proto->MaxReturnRegisters == 0 || proto->NoReturn);
        const bool hintAllowsKnownVoid =
            hint == nullptr || !hint->Returns.has_value() ||
            hint->Returns->empty() || hint->NoReturn == true;
        if (reg != SPName &&
            (isKnownNoReturnExternalCall(*call, Options) ||
             (regIndex >= 0 &&
              externalCallClobbersRegister(*call, reg, Options)) ||
             (knownVoidOrNoReturnProto && hintAllowsKnownVoid) ||
             hintKnownVoidOrNoReturn)) {
          sawDontCare = true;
          stopped = true;
          break;
        }
        // RAX 等返回寄存器（regIndex < 0，不走 externalCallClobbersRegister）
        // 或无法证明 clobber：保守当 live 定义。
        return true;
      }
      if (stopped) {
        continue;
      }
      if (llvm::pred_empty(item.Block)) {
        if (reg == SPName || calleeSaved || isAbiInput) {
          // 入口 ABI 入参寄存器可能承载调用者传入的真实栈参数（callee-saved
          // 寄存器也可能在入口承载调用者值）：保守当 live 定义。
          return true;
        }
        // 入口其它寄存器（如 R10/R11/RAX）必未定义：本路径为 don't-care。
        sawDontCare = true;
        continue;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(item.Block)) {
        work.push_back({predecessor, nullptr, true});
      }
    }
    return !sawDontCare;
  }

  // 补位候选 store 里装的是不是本函数内刚计算/刚从 call 返回的 live 值。
  // 真正的对齐填充装的是 don't-care 值：入口未定义寄存器读或常量。把这类
  // live 值写进补位槽的形态只能是真实传出栈实参（D 被低估时）。
  bool padStoreCarriesLiveValue(llvm::StoreInst *store) {
    llvm::Value *value = stripValueCasts(store->getValueOperand());
    if (value == nullptr || llvm::isa<llvm::Constant>(value)) {
      return false;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
      if (load->isVolatile() || load->isAtomic()) {
        return true;
      }
      if (isRegisterGlobal(load->getPointerOperand())) {
        return registerLoadHasReachingDefinition(
            *load, registerNameOf(load->getPointerOperand()));
      }
      // 从内存 load 回来的值是局部计算结果，不是 don't-care 填充。
      return true;
    }
    // SSA 计算值、call 返回值、phi、形参等明确的函数内数据流值。
    return true;
  }

  // pad 槽正上方（pad+8）是否紧贴着一条到达本 call 的 push（序言
  // callee-saved 保存槽除外）：传出实参 push 从最低槽起逐槽填满，pad
  // 正上方还有真实 push 说明真实 outgoing 区越出了按 D_est 算出的
  // [sp, sp+D_est)，pad 候选其实夹在两个传出实参之间。
  bool hasPushAbovePadInOutgoingRun(llvm::CallBase &call,
                                    const NativeStackAddress &pad) {
    std::optional<NativeStackAddress> above =
        nativeStackAddressWithOffset(pad, 8);
    if (!above) {
      return false;
    }
    SlotKey aboveKey = slotKey(*above);
    if (PrologueSaveSlots.count(aboveKey) != 0) {
      return false;
    }
    SlotDefs defs = defsAt(&call, aboveKey);
    if (defs.Unresolved || defs.Stores.empty()) {
      return false;
    }
    for (llvm::StoreInst *store : defs.Stores) {
      auto record = PushRecordByStore.find(store);
      if (record == PushRecordByStore.end() ||
          record->second.Key != aboveKey) {
        return false;
      }
    }
    return true;
  }

  // -------------------------------------------------------------------------
  // 调用点补位 push
  // -------------------------------------------------------------------------

  void identifyCallsitePads() {
    llvm::SmallPtrSet<llvm::StoreInst *, 16> crossBlockCounted;
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee == nullptr) {
        continue;
      }
      ++Summary.CallsSeen;
      const bool trace = TraceFunction == F.getName();
      auto found = CalleeInfo.find(callee);
      CalleeStackInfo info;
      if (found != CalleeInfo.end()) {
        info = found->second;
      }
      if (info.Variadic) {
        ++Summary.SkippedVariadicCallee;
        continue;
      }
      if (info.Escaped) {
        ++Summary.SkippedEscapedCallee;
        continue;
      }
      if (info.Incomplete) {
        ++Summary.SkippedIncompleteStackInputs;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " incomplete-stack-inputs\n";
        }
        continue;
      }
      if (!info.Known) {
        ++Summary.SkippedUnknownCallee;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " unknown-D\n";
        }
        continue;
      }
      // 不论有没有补位槽，先把该调用点的 outgoing 参数区登记下来：
      // 回收 pop 只可能出现在这些槽上（见 header 的不变式）。
      std::optional<NativeStackAddress> sp =
          Addresses.stackPointerBefore(*call);
      if (!sp) {
        ++Summary.SkippedNoStackPointer;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " D=" << info.Bytes
                       << " no-sp\n";
        }
        continue;
      }
      std::optional<NativeStackAddress> high =
          nativeStackAddressWithOffset(*sp,
                                       static_cast<int64_t>(
                                           llvm::alignTo(info.Bytes, 16)));
      if (!high) {
        continue;
      }
      const bool outgoingEscaped =
          outgoingRegionEscapes(*call, *sp, *high);
      if (!outgoingEscaped) {
        std::vector<SlotKey> region;
        for (int64_t off = 0; off < high->Offset - sp->Offset; off += 8) {
          if (std::optional<NativeStackAddress> slot =
                  nativeStackAddressWithOffset(*sp, off)) {
            region.push_back(slotKey(*slot));
          }
        }
        if (!region.empty()) {
          OutgoingRegionKeys.emplace(call, std::move(region));
        }
      }
      // 补位只在这个调用点的 outgoing 区不是 16 的倍数时存在。
      if (info.Bytes % 16 != 8) {
        continue;
      }
      std::optional<NativeStackAddress> pad =
          nativeStackAddressWithOffset(*sp, static_cast<int64_t>(info.Bytes));
      if (!pad) {
        continue;
      }
      ++Summary.PadSlotsFound;
      if (outgoingEscaped) {
        ++Summary.SkippedOutgoingEscaped;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " D=" << info.Bytes
                       << " pad_off=" << pad->Offset << " outgoing-escaped\n";
        }
        continue;
      }
      SlotDefs defs = defsAt(call, slotKey(*pad));
      if (defs.Unresolved) {
        ++Summary.PadDefsUnresolved;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " D=" << info.Bytes
                       << " pad_off=" << pad->Offset << " defs-unresolved\n";
        }
        continue;
      }
      if (defs.Stores.empty()) {
        // sub 形态：补位是纯 SP 调整，没有寄存器污染。
        ++Summary.PadDefsMissing;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " D=" << info.Bytes
                       << " pad_off=" << pad->Offset << " no-push-store\n";
        }
        continue;
      }
      bool allPush = true;
      for (llvm::StoreInst *store : defs.Stores) {
        auto record = PushRecordByStore.find(store);
        if (record == PushRecordByStore.end() ||
            record->second.Key != slotKey(*pad)) {
          allPush = false;
          break;
        }
      }
      if (!allPush) {
        ++Summary.PadDefsNonPush;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " D=" << info.Bytes
                       << " pad_off=" << pad->Offset << " defs-non-push\n";
        }
        continue;
      }
      // 健全性护栏：候选不能夹在传出实参之间（pad-between-stack-args 始终
      // 拒绝）。对未能证明 ExactUpperBound 的 callee，D 仍可能只是下界，
      // 继续保留 padStoreCarriesLiveValue。虽然前面已提前拒绝 Variadic /
      // Escaped / Incomplete / !Known，这里仍显式保留 !info.ExactUpperBound
      // 作为防御性不变量护栏：未来若放宽上方跳过条件或改动 ExactUpperBound
      // 定义，绝不能把非精确 D 当成上界而跳过 live-value 检查；只有已证
      // ExactUpperBound 的内部非变参 callee 才不需要该过度限制（活入口 /
      // 已 clobber / 局部计算值都可作为 16B 对齐补位 push）。
      const bool padSandwiched = hasPushAbovePadInOutgoingRun(*call, *pad);
      bool padCarriesLiveValue = false;
      if (!padSandwiched && !info.ExactUpperBound) {
        for (llvm::StoreInst *store : defs.Stores) {
          if (padStoreCarriesLiveValue(store)) {
            padCarriesLiveValue = true;
            break;
          }
        }
      }
      if (padSandwiched || padCarriesLiveValue) {
        ++Summary.PadDefsNonPush;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " D=" << info.Bytes
                       << " pad_off=" << pad->Offset << " "
                       << (padSandwiched ? "pad-between-stack-args"
                                         : "pad-carries-live-value")
                       << "\n";
        }
        continue;
      }
      if (defs.Stores.size() > 1) {
        ++Summary.PadPushesSharedDefs;
      }
      std::string registers;
      for (llvm::StoreInst *store : defs.Stores) {
        CallsitePadPushes.insert(store);
        PadPushSet.insert(store);
        if (store->getParent() != call->getParent() &&
            crossBlockCounted.insert(store).second) {
          ++Summary.PadPushesCrossBlock;
        }
        auto record = PushRecordByStore.find(store);
        if (record != PushRecordByStore.end()) {
          if (!registers.empty()) {
            registers += ",";
          }
          registers += record->second.Register.empty()
                           ? std::string("?")
                           : record->second.Register;
        }
      }
      if (trace) {
        llvm::errs() << "PADTRACE " << F.getName() << " call="
                     << callee->getName() << " D=" << info.Bytes
                     << " pad_off=" << pad->Offset
                     << " defs=" << defs.Stores.size()
                     << " push_regs=" << registers
                     << (defs.Stores.size() > 1 ? " shared" : "")
                     << (defs.Stores.front()->getParent() != call->getParent()
                             ? " cross-block"
                             : "")
                     << (defs.BlockedByCall ? " blocked" : "")
                     << "\n";
      }
    }
  }

  // -------------------------------------------------------------------------
  // 纯外部调用 clobber 的调用点补位 push
  //
  // 动态 alloca / 外部变参调用之后，lifter 可能把调用点的 8 字节补位写成
  // `push %caller_saved`。这个寄存器的值在到达 push 之前已经被标准外部调用
  // 破坏，push 写进补位槽的是 don't-care 值；只要该槽在调用后的回收路径上
  // 没有真实读者，就可以只删 store，保留 `@RSP -= 8`。
  // -------------------------------------------------------------------------

  using ValueDeltaMap = llvm::DenseMap<const llvm::Value *, int64_t>;
  using PtrDeltaMap = ValueDeltaMap;

  static std::optional<int64_t> deltaOf(const ValueDeltaMap &deltas,
                                        const llvm::Value *value) {
    if (value == nullptr) {
      return std::nullopt;
    }
    auto found = deltas.find(value);
    if (found == deltas.end()) {
      return std::nullopt;
    }
    return found->second;
  }

  // 块内 SP 偏移跟踪：只处理 load @RSP / 常量 add/sub 的线性链。
  static std::optional<int64_t>
  constantAddSubDelta(const ValueDeltaMap &deltas,
                      const llvm::Instruction &inst) {
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
    if (binary == nullptr || !binary->getType()->isIntegerTy(64)) {
      return std::nullopt;
    }
    auto *lhsConstant = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
    auto *rhsConstant = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
    switch (binary->getOpcode()) {
    case llvm::Instruction::Add:
      if (rhsConstant != nullptr) {
        if (std::optional<int64_t> base =
                deltaOf(deltas, binary->getOperand(0))) {
          return *base + rhsConstant->getSExtValue();
        }
      }
      if (lhsConstant != nullptr) {
        if (std::optional<int64_t> base =
                deltaOf(deltas, binary->getOperand(1))) {
          return *base + lhsConstant->getSExtValue();
        }
      }
      break;
    case llvm::Instruction::Sub:
      if (rhsConstant != nullptr) {
        if (std::optional<int64_t> base =
                deltaOf(deltas, binary->getOperand(0))) {
          return *base - rhsConstant->getSExtValue();
        }
      }
      break;
    default:
      break;
    }
    return std::nullopt;
  }

  static std::optional<int64_t>
  pointerDelta(const ValueDeltaMap &deltas, const llvm::Value *pointer) {
    auto *integer = llvm::dyn_cast_or_null<llvm::IntToPtrInst>(pointer);
    if (integer == nullptr) {
      return std::nullopt;
    }
    return deltaOf(deltas, integer->getOperand(0));
  }

  uint64_t storeSizeOf(llvm::Type *type) const {
    std::optional<uint64_t> bytes = fixedStoreBytes(Layout, type);
    return bytes ? *bytes : 0;
  }

  // 局部偏移以 candidate push 之前的 SP 为 0；补位槽是 [-8, 0)。
  static bool overlapsPadSlot(int64_t offset, uint64_t size) {
    return overlapsRange(offset, size, -8, 0);
  }

  static bool overlapsRange(int64_t offset, uint64_t size, int64_t low,
                            int64_t high) {
    if (size == 0 || high <= low) {
      return false;
    }
    const __int128 width =
        static_cast<__int128>(high) - static_cast<__int128>(low);
    if (width <= static_cast<__int128>(UINT64_MAX)) {
      return nativeByteRangesOverlap(offset, size, low,
                                     static_cast<uint64_t>(width));
    }
    const __int128 start = static_cast<__int128>(offset);
    const __int128 end = start + static_cast<__int128>(size);
    return start < static_cast<__int128>(high) &&
           end > static_cast<__int128>(low);
  }

  static bool isLongDoubleStoreValue(const llvm::StoreInst &store) {
    llvm::Type *type = store.getValueOperand()->getType();
    return type->isIntegerTy(80) || type->isX86_FP80Ty();
  }

  bool isStackPointerValue(const llvm::Value *value) const {
    return isRegisterGlobal(value) && registerNameOf(value) == SPName;
  }

  static bool isNonStandardAbiStub(llvm::StringRef name) {
    return name == "__tls_get_addr" ||
           name.starts_with("_dl_runtime_resolve") || name == "__fentry__" ||
           name == "mcount" || name == "_mcount" ||
           name == "__cyg_profile_func_enter" ||
           name == "__cyg_profile_func_exit" || name == "__morestack";
  }

  static bool isStandardExternalClobber(const llvm::CallBase &call) {
    const llvm::Function *callee = call.getCalledFunction();
    if (callee == nullptr || !callee->isDeclaration()) {
      return false;
    }
    return !isNonStandardAbiStub(callee->getName());
  }

  bool isPartialWriteToRegister(const llvm::CallBase &call,
                                llvm::StringRef registerName) const {
    const llvm::Function *callee = call.getCalledFunction();
    if (callee == nullptr || call.arg_empty() ||
        !callee->getName().starts_with("notdec.partial_write.")) {
      return false;
    }
    return isRegisterGlobal(call.getArgOperand(0)) &&
           registerNameOf(call.getArgOperand(0)) == registerName;
  }

  bool instructionWritesRegister(const llvm::Instruction &inst,
                                 llvm::StringRef registerName) const {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      return isRegisterGlobal(store->getPointerOperand()) &&
             registerNameOf(store->getPointerOperand()) == registerName;
    }
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    return call != nullptr && isPartialWriteToRegister(*call, registerName);
  }

  bool isClobberEligibleRegister(llvm::StringRef name) const {
    if (name.empty() || name == SPName ||
        CalleeSaved.count(name.str()) != 0) {
      return false;
    }
    bool callerSaved = false;
    for (llvm::StringRef candidate :
         {"RDI", "RSI", "RCX", "R8", "R9", "R10", "R11"}) {
      if (name == candidate) {
        callerSaved = true;
        break;
      }
    }
    if (!callerSaved) {
      return false;
    }
    for (const NativeAbiParamEntry &output : Abi.Outputs) {
      if (output.Storage.Kind == NativeAbiStorageKind::Register &&
          output.Storage.Name == name) {
        return false;
      }
    }
    return true;
  }

  // push 候选比 ret 死值判定多放行 RDX（返回寄存器仍由 clobber 证据与
  // RDX 外部原型规则把关），RAX 与 callee-saved 仍不放行。
  bool isClobberCandidateForPush(llvm::StringRef name) const {
    return clobberRegisterIndex(name) >= 0 &&
           CalleeSaved.count(name.str()) == 0 && name != SPName;
  }

  bool isKnownNoReturnExternalCall(
      const llvm::CallBase &call,
      const NativeStackPadSlotOptions &options) const {
    const llvm::Function *callee = call.getCalledFunction();
    if (call.isInlineAsm() || callee == nullptr ||
        !callee->isDeclaration()) {
      return false;
    }
    // 用户显式覆写原型优先，并直接以 NoReturn 结论返回，不再落入
    // error/error_at_line 的硬编码状态值推断分支。
    if (const NativeExternalPrototype *userProto =
            lookupNativeExternalPrototype(options.ExternalPrototypes,
                                          callee->getName())) {
      return userProto->NoReturn;
    }
    const NativeExternalPrototype *proto = lookupNativeExternalPrototype(
        defaultNativeExternalPrototypes(), callee->getName());
    if (proto != nullptr && proto->NoReturn) {
      return true;
    }
    // `error`/`error_at_line` 只有在 status(@RDI) 的低 32 位（C `int`）为非零
    // 常量时才 noreturn：低 32 位为 0 时会正常返回（即使高 32 位非零）。
    // 只在同基本块内反向找最近一次 @RDI 写，遇到非 lifter helper 调用、块首
    // 或无法解析的 @RDI 写就保守放弃。
    if (callee->getName() != "error" &&
        callee->getName() != "error_at_line") {
      return false;
    }
    if (call.getParent() == nullptr) {
      return false;
    }
    for (const llvm::Instruction *inst = call.getPrevNode(); inst != nullptr;
         inst = inst->getPrevNode()) {
      if (auto *callInst = llvm::dyn_cast<llvm::CallBase>(inst)) {
        if (!isLifterHelperCall(*callInst)) {
          return false;
        }
        if (auto parsed = parseNativeRegisterPartialWrite(*callInst)) {
          if (parsed->Global != nullptr &&
              isRegisterGlobal(parsed->Global) &&
              registerNameOf(parsed->Global) == "RDI") {
            if (parsed->BitOffset != 0 || parsed->WriteWidth < 32) {
              return false;
            }
            auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(parsed->Value);
            return constant != nullptr &&
                   (constant->getZExtValue() & 0xffffffffULL) != 0;
          }
          continue;
        }
        const llvm::Function *helperCallee = callInst->getCalledFunction();
        if (helperCallee != nullptr &&
            helperCallee->getName().starts_with(
                "notdec.partial_write.") &&
            !callInst->arg_empty() &&
            isRegisterGlobal(callInst->getArgOperand(0)) &&
            registerNameOf(callInst->getArgOperand(0)) == "RDI") {
          // 无法解析的 @RDI partial_write：不能证明写入值。
          return false;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
        if (isRegisterGlobal(store->getPointerOperand()) &&
            registerNameOf(store->getPointerOperand()) == "RDI") {
          auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
          return constant != nullptr &&
                 (constant->getZExtValue() & 0xffffffffULL) != 0;
        }
        continue;
      }
      if (auto *rmw = llvm::dyn_cast<llvm::AtomicRMWInst>(inst)) {
        if (isRegisterGlobal(rmw->getPointerOperand()) &&
            registerNameOf(rmw->getPointerOperand()) == "RDI") {
          return false;
        }
        continue;
      }
      if (auto *cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(inst)) {
        if (isRegisterGlobal(cmpxchg->getPointerOperand()) &&
            registerNameOf(cmpxchg->getPointerOperand()) == "RDI") {
          return false;
        }
        continue;
      }
    }
    return false;
  }

  // 不可恢复中止 / 立即退出类外部调用白名单：调用后不返回、不栈展开、不跨
  // 帧跳转，也不执行用户 atexit / C++ 析构 / error_print_progname 回调；
  // 标准 SysV x86-64 ABI 下这些函数也不以 callee-saved 寄存器传参。用于
  // callee-saved pop 死值判定：仅当所有前向路径先本地全宽覆写该寄存器，或
  // 终结于这类调用时，才允许把该 pop 视为死回收。该中止截断模型与
  // NativeStackCanaryCleanup 及 truncateKnownAndDerivedNoReturnCalls 的既有
  // 模型一致。`exit`/`quick_exit` 会运行用户 atexit/析构回调，
  // `err`/`errx`/`verr`/`verrx`/`error`/`error_at_line` 可能调用用户
  // error_print_progname 回调，`_Unwind_Resume`/`__cxa_*`/`longjmp` 会栈展开
  // 或跨帧恢复，均不放行。全部条目都必须在
  // defaultNativeExternalPrototypes() 中带 `NoReturn=true` 原型。
  bool isTerminatingNoReturnExternalCall(const llvm::CallBase &call) const {
    if (!isKnownNoReturnExternalCall(call, Options)) {
      return false;
    }
    const llvm::Function *callee = call.getCalledFunction();
    if (callee == nullptr || !callee->isDeclaration() ||
        isNonStandardAbiStubName(callee->getName())) {
      return false;
    }
    llvm::StringRef name = callee->getName();
    return name == "__stack_chk_fail" || name == "abort" ||
           name == "_exit" || name == "__assert_fail" ||
           name == "__assert_perror_fail" || name == "__assert";
  }

  // 确定不读栈实参的调用：内部函数 D 已知为 0，或已知原型非变参外部
  // 函数的全部实参都落在寄存器里（FixedArgs <= 6 且无显式寄存器槽表）。
  bool isZeroStackArgCall(const llvm::CallBase &call) const {
    const llvm::Function *callee = call.getCalledFunction();
    if (call.isInlineAsm() || callee == nullptr) {
      return false;
    }
    if (!callee->isDeclaration()) {
      if (callee->isVarArg() || call.getFunctionType()->isVarArg() ||
          callee->getCallingConv() != llvm::CallingConv::C ||
          call.getCallingConv() != llvm::CallingConv::C) {
        return false;
      }
      auto found = CalleeInfo.find(callee);
      if (found == CalleeInfo.end()) {
        return false;
      }
      const CalleeStackInfo &info = found->second;
      return info.Known && !info.Variadic && !info.Escaped &&
             !info.Incomplete && info.StackBalanced && info.Bytes == 0;
    }
    if (callee->isVarArg() || call.getFunctionType()->isVarArg() ||
        callee->getCallingConv() != llvm::CallingConv::C ||
        call.getCallingConv() != llvm::CallingConv::C) {
      return false;
    }
    if (const NativeExternalPrototype *userProto =
            lookupNativeExternalPrototype(Options.ExternalPrototypes,
                                          callee->getName())) {
      if (userProto->VarArg || !userProto->ParamSlots.empty()) {
        return false;
      }
      if (!userProto->CallingConvention.empty() &&
          userProto->CallingConvention != "sysv" &&
          userProto->CallingConvention != "cdecl") {
        return false;
      }
      // 无类型用户原型无法排除 long double / 大结构体显式栈参，只有
      // FixedArgs == 0 才能证明栈字节数为 0。
      std::optional<uint64_t> userStackBytes =
          externalPrototypeFixedStackBytesForPad(*userProto);
      return userStackBytes && *userStackBytes == 0;
    }
    const NativeExternalPrototype *proto = lookupNativeExternalPrototype(
        defaultNativeExternalPrototypes(), callee->getName());
    if (proto == nullptr || proto->VarArg || !proto->ParamSlots.empty()) {
      return false;
    }
    if (!proto->CallingConvention.empty() &&
        proto->CallingConvention != "sysv" &&
        proto->CallingConvention != "cdecl") {
      return false;
    }
    if (proto->TypedParams.empty()) {
      return proto->FixedArgs <= 6;
    }
    std::optional<uint64_t> fixedStackBytes =
        externalPrototypeFixedStackBytesForPad(*proto);
    return fixedStackBytes && *fixedStackBytes == 0;
  }

  // 从 load @REG 反向做有界 CFG 搜索：每条路径必须停在能 clobber 该寄存器的
  // 调用上（标准外部声明，或摘要判定为 Must/May 的内部调用），不能经过该
  // 寄存器的任何写（ignoredWrites 中的回收 pop 写除外）。May 摘要只在与
  // load @REG 同块直连、且寄存器不是 RDX 时才算 clobber 停止，杜绝
  // discriminated-union 返回寄存器误杀。路径到达函数入口时只有 R11（非形参、
  // 非返回值、非静态链、非 callee-saved，入口必未定义）允许不再继续寻找，
  // 但整次搜索仍须至少见过一次 clobber。
  bool hasPureExternalClobber(
      llvm::LoadInst &load, llvm::StringRef registerName,
      const llvm::SmallPtrSetImpl<llvm::StoreInst *> *ignoredWrites = nullptr) {
    struct WorkItem {
      llvm::BasicBlock *Block = nullptr;
      llvm::Instruction *Stop = nullptr;
      bool FullBlock = false;
    };
    std::vector<WorkItem> work;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visited;
    work.push_back({load.getParent(), load.getPrevNode(), false});
    constexpr size_t MaxBlocks = 1024;
    constexpr size_t MaxInstructions = 131072;
    size_t scanned = 0;
    bool sawClobber = false;
    int regIndex = clobberRegisterIndex(registerName);
    uint8_t regBit =
        regIndex >= 0 ? static_cast<uint8_t>(1u << regIndex) : uint8_t(0);
    while (!work.empty()) {
      WorkItem item = work.back();
      work.pop_back();
      if (item.Block == nullptr) {
        return false;
      }
      // startBlock 的前缀扫描不能登记 visited：循环回边必须再从 terminator
      // 完整扫一遍，才能看到 load 之后后缀里的写/调用。
      if (item.FullBlock) {
        if (!visited.insert(item.Block).second) {
          continue;
        }
        if (visited.size() > MaxBlocks) {
          return false;
        }
      }
      llvm::Instruction *inst =
          item.FullBlock ? item.Block->getTerminator() : item.Stop;
      bool stopped = false;
      for (; inst != nullptr; inst = inst->getPrevNode()) {
        if (++scanned > MaxInstructions) {
          return false;
        }
        auto *asStore = llvm::dyn_cast<llvm::StoreInst>(inst);
        bool ignoredWrite = asStore != nullptr && ignoredWrites != nullptr &&
                            ignoredWrites->count(asStore) != 0;
        if (!ignoredWrite &&
            instructionWritesRegister(*inst, registerName)) {
          return false;
        }
        auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
        if (call == nullptr || isLifterHelper(*call)) {
          continue;
        }
        const llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr && !callee->isDeclaration()) {
          auto found = ClobberInfo.find(callee);
          if (found == ClobberInfo.end() || regBit == 0) {
            return false;
          }
          const CalleeClobberInfo &info = found->second;
          if ((info.Preserves & regBit) != 0) {
            continue;
          }
          if ((info.MustExternalClobber & regBit) != 0) {
            sawClobber = true;
            stopped = true;
            break;
          }
          if ((info.MayExternalClobber & regBit) != 0 &&
              registerName != "RDX" &&
              call->getParent() == load.getParent()) {
            sawClobber = true;
            stopped = true;
            break;
          }
          return false;
        }
        if (!externalCallClobbersRegister(*call, registerName, Options)) {
          return false;
        }
        sawClobber = true;
        stopped = true;
        break;
      }
      if (stopped) {
        continue;
      }
      if (llvm::pred_empty(item.Block)) {
        if (registerName != "R11") {
          return false;
        }
        // R11 在入口必未定义：这条路径不再向前找，但整次搜索必须
        // 至少在别的路径上见过一次 clobber（最终由 sawClobber 把关）。
        continue;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(item.Block)) {
        work.push_back({predecessor, nullptr, true});
      }
    }
    return sawClobber;
  }

  struct ForwardLayoutOptions {
    ForwardLayoutOptions()
        : InitialDelta(-8), PadLow(-8), PadHigh(0), IsFp80Pair(false),
          RequireKnownCalleeD(false), TrustedReclaimLoads(nullptr),
          RejectedReclaimLoads(nullptr), IgnoredReads(nullptr) {}
    int64_t InitialDelta;
    int64_t PadLow;
    int64_t PadHigh;
    bool IsFp80Pair;
    // 块内已知 D 模式：要求每个可达非 noreturn 调用都是 D 精确已知的
    // 内部函数且布局逐字节对齐（见 validateForwardLayout）。
    bool RequireKnownCalleeD;
    // 共归纳不动点中已收集、待确认的回收 pop load：临时信任其死值，
    // 最终由不动点收缩保证（见 identifyClobberedCallsitePads）。
    const llvm::SmallPtrSetImpl<llvm::LoadInst *> *TrustedReclaimLoads;
    // 被 badOffsets / PrologueSaveSlots 过滤掉的 pop load：禁止在
    // isDeadPadReclaim 中经本地覆写/终止路径回退重新放行。
    const llvm::SmallPtrSetImpl<llvm::LoadInst *> *RejectedReclaimLoads;
    const llvm::SmallPtrSetImpl<const llvm::LoadInst *> *IgnoredReads;
  };

  // 前向 outgoing 区检查。deltas 的锚点已平移到 candidate push 之前的 SP。
  bool validateForwardLayout(
      llvm::StoreInst &padStore, ValueDeltaMap &deltas,
      llvm::SmallPtrSetImpl<llvm::LoadInst *> &verifiedReclaims,
      const ForwardLayoutOptions &options = ForwardLayoutOptions()) {
    constexpr size_t MaxForwardBlocks = 16;
    constexpr size_t MaxForwardInsts = 512;
    llvm::SmallPtrSet<llvm::BasicBlock *, 16> active;
    llvm::SmallPtrSet<llvm::BasicBlock *, 16> done;
    llvm::DenseMap<llvm::BasicBlock *, int64_t> entryDeltas;
    size_t blocks = 0;
    size_t instructions = 0;
    llvm::BasicBlock *startBlock = padStore.getParent();
    llvm::Instruction *startInst = padStore.getNextNode();

    std::function<bool(llvm::BasicBlock *, int64_t)> visit =
        [&](llvm::BasicBlock *block, int64_t entryDelta) -> bool {
      if (block == nullptr || active.count(block) != 0) {
        return false;
      }
      if (done.count(block) != 0) {
        auto found = entryDeltas.find(block);
        return found != entryDeltas.end() && found->second == entryDelta;
      }
      if (++blocks > MaxForwardBlocks) {
        return false;
      }
      active.insert(block);
      entryDeltas[block] = entryDelta;
      int64_t currentDelta = entryDelta;
      llvm::Instruction *inst =
          block == startBlock ? startInst : &block->front();
      for (; inst != nullptr; inst = inst->getNextNode()) {
        if (++instructions > MaxForwardInsts) {
          active.erase(block);
          return false;
        }
        if (!outgoingOperandsAreContained(*inst, deltas)) {
          active.erase(block);
          return false;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
          if (isStackPointerValue(load->getPointerOperand())) {
            if (load->getType()->isIntegerTy(64)) {
              deltas[load] = currentDelta;
            }
            continue;
          }
          std::optional<int64_t> offset =
              pointerDelta(deltas, load->getPointerOperand());
          if (offset) {
            uint64_t loadBytes = storeSizeOf(load->getType());
            if (loadBytes == 0) {
              active.erase(block);
              return false;
            }
            if (overlapsRange(*offset, loadBytes, options.PadLow,
                              options.PadHigh)) {
              active.erase(block);
              return false;
            }
          }
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
          if (isStackPointerValue(store->getPointerOperand())) {
            std::optional<int64_t> next =
                deltaOf(deltas, store->getValueOperand());
            if (!next) {
              active.erase(block);
              return false;
            }
            currentDelta = *next;
            if (currentDelta >= 0) {
              active.erase(block);
              return false;
            }
            continue;
          }
          std::optional<int64_t> offset =
              pointerDelta(deltas, store->getPointerOperand());
          // fp80 槽在调用前允许同槽 -16 位置（options.PadLow）的非
          // volatile/non-atomic i80/x86_fp80 覆写复用；与 verifyReclaim
          // 的调用后复用（sawLongDoubleReuse）同理。
          bool isFp80Reuse = offset && options.IsFp80Pair &&
                             *offset == options.PadLow &&
                             !store->isVolatile() && !store->isAtomic() &&
                             isLongDoubleStoreValue(*store);
          if (offset && !isFp80Reuse) {
            uint64_t storeBytes =
                storeSizeOf(store->getValueOperand()->getType());
            if (storeBytes == 0) {
              active.erase(block);
              return false;
            }
            if (overlapsRange(*offset, storeBytes, options.PadLow,
                              options.PadHigh)) {
              active.erase(block);
              return false;
            }
          }
          continue;
        }
        if (std::optional<int64_t> next =
                constantAddSubDelta(deltas, *inst)) {
          deltas[inst] = *next;
        }
        auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
        if (call != nullptr) {
          if (isLifterHelper(*call)) {
            continue;
          }
          if (options.IsFp80Pair) {
            // long double 槽上方/下方都可能有其它实参：只需调用点仍在
            // 16 字节槽之下（含槽本身），且 SP 保持 8 对齐。不做
            // CalleeInfo.Bytes == -currentDelta-8 的精确校验。
            if (currentDelta > options.PadLow ||
                (-currentDelta) % 8 != 0) {
              active.erase(block);
              return false;
            }
          } else if (currentDelta > -16 || (-currentDelta) % 16 != 0) {
            active.erase(block);
            return false;
          }
          if (isKnownNoReturnExternalCall(*call, Options)) {
            active.erase(block);
            done.insert(block);
            return true;
          }
          llvm::Function *callee = call->getCalledFunction();
          if (options.RequireKnownCalleeD) {
            // 块内已知 D 模式：每个可达非 noreturn 调用都必须是 D 精确
            // 已知的内部函数（或带调用点提示钉死 D 的调用），且栈实参
            // 字节数与当前 outgoing 区布局逐字节对齐。
            bool calleeMatches = false;
            bool exactInternalCallee = false;
            if (callee != nullptr && !callee->isDeclaration()) {
              auto found = CalleeInfo.find(callee);
              if (found != CalleeInfo.end() &&
                  found->second.ExactUpperBound) {
                exactInternalCallee = true;
                const CalleeStackInfo &info = found->second;
                calleeMatches =
                    info.Bytes % 16 == 8 &&
                    info.Bytes ==
                        static_cast<uint64_t>(-currentDelta - 8);
              }
            }
            if (!exactInternalCallee) {
              // 仅对未证 ExactUpperBound 的调用（外部/间接/变参/逃逸/不完整）
              // 查询调用点提示；已证精确的内部 callee 以静态 info.Bytes 为准，
              // 冲突 hint 不能静默覆盖静态精确值。提示给出的 D 必须是 8 字节
              // 对齐补位形状且与当前 outgoing 区布局精确相等，否则不匹配、
              // 保守拒绝，绝不误删真实栈实参。
              if (std::optional<uint64_t> hintD =
                      hintedCallsiteStackBytes(*call, Options)) {
                calleeMatches =
                    *hintD % 16 == 8 &&
                    *hintD == static_cast<uint64_t>(-currentDelta - 8);
              }
            }
            if (!calleeMatches) {
              active.erase(block);
              return false;
            }
          } else if (!options.IsFp80Pair && callee != nullptr &&
                     !callee->isDeclaration()) {
            auto found = CalleeInfo.find(callee);
            if (found != CalleeInfo.end()) {
              const CalleeStackInfo &info = found->second;
              if (info.Known && !info.Variadic && !info.Escaped &&
                  !info.Incomplete &&
                  info.Bytes !=
                      static_cast<uint64_t>(-currentDelta - 8)) {
                active.erase(block);
                return false;
              }
            }
          }
          if (!verifyReclaim(*call, currentDelta, deltas,
                             verifiedReclaims, options)) {
            active.erase(block);
            return false;
          }
          active.erase(block);
          done.insert(block);
          return true;
        }
        if (llvm::isa<llvm::ReturnInst>(inst) ||
            llvm::isa<llvm::UnreachableInst>(inst)) {
          active.erase(block);
          return false;
        }
        if (inst->isTerminator()) {
          if (inst->getNumSuccessors() == 0) {
            active.erase(block);
            return false;
          }
          for (unsigned successor = 0;
               successor < inst->getNumSuccessors(); ++successor) {
            if (!visit(inst->getSuccessor(successor), currentDelta)) {
              active.erase(block);
              return false;
            }
          }
          active.erase(block);
          done.insert(block);
          return true;
        }
      }
      active.erase(block);
      return false;
    };
    return visit(startBlock, options.InitialDelta);
  }

  // 调用后栈回收：只允许常量 @RSP 调整和 pop 序列，最多穿透 2 跳无条件分支。
  bool verifyReclaim(llvm::CallBase &call, int64_t callDelta,
                     ValueDeltaMap &deltas,
                     llvm::SmallPtrSetImpl<llvm::LoadInst *> &verified,
                     const ForwardLayoutOptions &options =
                         ForwardLayoutOptions()) {
    constexpr size_t MaxReclaimInsts = 512;
    llvm::BasicBlock *block = call.getParent();
    llvm::Instruction *inst = call.getNextNode();
    int64_t delta = callDelta;
    unsigned branchHops = 0;
    unsigned crossedZeroArgCalls = 0;
    bool sawLongDoubleReuse = false;
    PtrDeltaMap ptrDeltas;
    size_t scanned = 0;
    auto pointerOffset =
        [&](const llvm::Value *pointer) -> std::optional<int64_t> {
      auto found = ptrDeltas.find(pointer);
      if (found != ptrDeltas.end()) {
        return found->second;
      }
      return pointerDelta(deltas, pointer);
    };
    auto trackPointerDelta = [&](const llvm::Instruction &inst) {
      if (auto *integer = llvm::dyn_cast<llvm::IntToPtrInst>(&inst)) {
        if (auto base = deltaOf(deltas, integer->getOperand(0))) {
          ptrDeltas[integer] = *base;
        }
        return;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst)) {
        auto found = ptrDeltas.find(gep->getPointerOperand());
        if (found == ptrDeltas.end()) {
          return;
        }
        llvm::APInt byteOffset(
            Layout.getIndexSizeInBits(gep->getPointerAddressSpace()), 0);
        if (!gep->accumulateConstantOffset(Layout, byteOffset) ||
            byteOffset.getBitWidth() > 64) {
          return;
        }
        __int128 sum = static_cast<__int128>(found->second) +
                       static_cast<__int128>(byteOffset.getSExtValue());
        if (sum >= static_cast<__int128>(
                       std::numeric_limits<int64_t>::min()) &&
            sum <=
                static_cast<__int128>(std::numeric_limits<int64_t>::max())) {
          ptrDeltas[gep] = static_cast<int64_t>(sum);
        }
        return;
      }
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(&inst)) {
        auto found = ptrDeltas.find(cast->getOperand(0));
        if (found != ptrDeltas.end()) {
          ptrDeltas[cast] = found->second;
        }
        return;
      }
      if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(&inst)) {
        auto found = ptrDeltas.find(cast->getOperand(0));
        if (found != ptrDeltas.end()) {
          ptrDeltas[cast] = found->second;
        }
      }
    };
    auto outgoingPointerOperandsContained =
        [&](const llvm::Instruction &inst) {
      for (unsigned index = 0; index < inst.getNumOperands(); ++index) {
        auto found = ptrDeltas.find(inst.getOperand(index));
        if (found == ptrDeltas.end()) {
          continue;
        }
        int64_t offset = found->second;
        if (offset < callDelta || offset >= 0) {
          continue;
        }
        if (llvm::isa<llvm::GetElementPtrInst>(inst)) {
          if (index == 0) {
            continue;
          }
          return false;
        }
        if (llvm::isa<llvm::BitCastInst>(inst) ||
            llvm::isa<llvm::AddrSpaceCastInst>(inst)) {
          if (index == 0) {
            continue;
          }
          return false;
        }
        if (llvm::isa<llvm::StoreInst>(inst)) {
          if (index == llvm::StoreInst::getPointerOperandIndex()) {
            continue;
          }
          return false;
        }
        return false;
      }
      return true;
    };
    while (true) {
      if (inst == nullptr) {
        return false;
      }
      bool followedBranch = false;
      for (; inst != nullptr; inst = inst->getNextNode()) {
        if (++scanned > MaxReclaimInsts) {
          return false;
        }
        if (!llvm::isa<llvm::LoadInst>(inst) &&
            (!outgoingOperandsAreContained(*inst, deltas) ||
             !outgoingPointerOperandsContained(*inst))) {
          return false;
        }
        trackPointerDelta(*inst);
        if (auto *otherCall = llvm::dyn_cast<llvm::CallBase>(inst)) {
          if (!isLifterHelper(*otherCall)) {
            if (isKnownNoReturnExternalCall(*otherCall, Options)) {
              return true;
            }
            if (options.IsFp80Pair && sawLongDoubleReuse) {
              sawLongDoubleReuse = false;
              continue;
            }
            if (delta <= -16 && (-delta) % 16 == 0 &&
                crossedZeroArgCalls < 3 && isZeroStackArgCall(*otherCall)) {
              ++crossedZeroArgCalls;
              continue;
            }
            return false;
          }
          continue;
        }
        if (llvm::isa<llvm::ReturnInst>(inst)) {
          return false;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
          if (isStackPointerValue(load->getPointerOperand())) {
            if (load->getType()->isIntegerTy(64)) {
              deltas[load] = delta;
            }
            continue;
          }
          std::optional<int64_t> offset =
              pointerOffset(load->getPointerOperand());
          if (offset) {
            uint64_t loadBytes = storeSizeOf(load->getType());
            if (loadBytes == 0) {
              return false;
            }
            if (overlapsRange(*offset, loadBytes, options.PadLow,
                              options.PadHigh)) {
              bool dead = isDeadPadReclaim(*load, verified, options);
              if (options.IsFp80Pair) {
                bool atSlotEdge =
                    *offset == options.PadLow || *offset == -8;
                if (!atSlotEdge || loadBytes != 8 || !dead) {
                  return false;
                }
              } else if (*offset != options.PadLow || loadBytes != 8 ||
                         !dead) {
                return false;
              }
            }
          }
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
          if (isStackPointerValue(store->getPointerOperand())) {
            std::optional<int64_t> next =
                deltaOf(deltas, store->getValueOperand());
            if (!next) {
              return false;
            }
            delta = *next;
            if (options.IsFp80Pair && delta >= 0) {
              if (delta == 0 &&
                  !Addresses.stackPointerBefore(call).has_value() &&
                  callDelta < 0 &&
                  hasPostReclaimOutgoingSlotRead(
                      store, -callDelta, true, &deltas, &ptrDeltas)) {
                return false;
              }
              return true;
            }
            if (delta > 0) {
              return false;
            }
            if (delta == 0) {
              if (!Addresses.stackPointerBefore(call).has_value() &&
                  callDelta < 0 &&
                  hasPostReclaimOutgoingSlotRead(
                      store, -callDelta, true, &deltas, &ptrDeltas)) {
                return false;
              }
              return true;
            }
            continue;
          }
          if (options.IsFp80Pair && !store->isVolatile() &&
              !store->isAtomic() && isLongDoubleStoreValue(*store)) {
            std::optional<int64_t> offset =
                pointerOffset(store->getPointerOperand());
            if (offset && *offset == options.PadLow) {
              sawLongDoubleReuse = true;
            }
          }
          continue;
        }
        if (std::optional<int64_t> next =
                constantAddSubDelta(deltas, *inst)) {
          deltas[inst] = *next;
        }
        if (inst->isTerminator()) {
          auto *branch = llvm::dyn_cast<llvm::BranchInst>(inst);
          if (branch == nullptr || branch->isConditional() ||
              ++branchHops > 2) {
            return false;
          }
          block = branch->getSuccessor(0);
          if (block == nullptr) {
            return false;
          }
          inst = &block->front();
          followedBranch = true;
          break;
        }
      }
      if (!followedBranch) {
        return false;
      }
    }
  }

  bool isDeadPadReclaim(
      llvm::LoadInst &load,
      llvm::SmallPtrSetImpl<llvm::LoadInst *> &verified,
      const ForwardLayoutOptions &options = ForwardLayoutOptions()) {
    if (options.RejectedReclaimLoads != nullptr &&
        options.RejectedReclaimLoads->count(&load) != 0) {
      return false;
    }
    if (load.isVolatile() || load.isAtomic() || !load.hasOneUse() ||
        !load.getType()->isIntegerTy(64)) {
      return false;
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(*load.user_begin());
    if (store == nullptr || store->getValueOperand() != &load ||
        store->getParent() != load.getParent()) {
      return false;
    }
    bool storeFollows = false;
    for (llvm::Instruction *inst = load.getNextNode(); inst != nullptr;
         inst = inst->getNextNode()) {
      if (inst == store) {
        storeFollows = true;
        break;
      }
      if (inst->isTerminator()) {
        break;
      }
    }
    if (!storeFollows || !isRegisterGlobal(store->getPointerOperand())) {
      return false;
    }
    std::string popRegister = registerNameOf(store->getPointerOperand());
    // callee-saved pop 不在此直接拒绝：仅当 PopRecord 已定稿 Rewrite
    // （PopRecordByLoad 复用）或本地全宽覆写能证明死值时才放行，见下。
    if (popRegister.empty() || popRegister == SPName) {
      return false;
    }
    if (options.TrustedReclaimLoads != nullptr &&
        options.TrustedReclaimLoads->count(&load) != 0) {
      verified.insert(&load);
      return true;
    }
    // PopRecord 已被 applyPairFixpoint 定稿为 Rewrite（applyRewrites
    // 会直接删除这条 load 与 RegisterStore）：回收集里复用该结论，
    // 不再用 RequireLocalOverwriteOnly 的 isRegisterDeadAfter 反过来
    // 拒绝 callee-saved pop（如 pop %r14/%r15 后无本地覆写直接返回）。
    auto recordFound = PopRecordByLoad.find(&load);
    if (recordFound != PopRecordByLoad.end() &&
        recordFound->second->Rewrite) {
      verified.insert(&load);
      return true;
    }
    const bool requireLocalOverwriteOnly =
        CalleeSaved.count(popRegister) != 0;
    // callee-saved pop 在 clobbered 候选校验里只能凭已被收集进
    // TrustedReclaimLoads 的回收 load 放行；否则 badOffsets/PrologueSaveSlots
    // 逐掉的 pop 会被本地覆写或终止路径回退重新放行（如 push %rbx / pop %rbx
    // 同槽的真实保存恢复）。
    if (requireLocalOverwriteOnly &&
        options.TrustedReclaimLoads != nullptr &&
        options.TrustedReclaimLoads->count(&load) == 0) {
      return false;
    }
    if (!isRegisterDeadAfter(*store, popRegister, options.IgnoredReads,
                             requireLocalOverwriteOnly)) {
      return false;
    }
    verified.insert(&load);
    return true;
  }

  bool registerRead(const llvm::Instruction &inst,
                    llvm::StringRef registerName) const {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      return isRegisterGlobal(load->getPointerOperand()) &&
             registerNameOf(load->getPointerOperand()) == registerName;
    }
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      return false;
    }
    const llvm::Function *callee = call->getCalledFunction();
    if (callee == nullptr || call->arg_empty() ||
        !callee->getName().starts_with("notdec.partial_read.")) {
      return false;
    }
    return isRegisterGlobal(call->getArgOperand(0)) &&
           registerNameOf(call->getArgOperand(0)) == registerName;
  }

  bool registerFullyOverwritten(const llvm::Instruction &inst,
                                llvm::StringRef registerName,
                                uint64_t fullWidth) const {
    if (fullWidth == 0) {
      return false;
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr || !isRegisterGlobal(store->getPointerOperand()) ||
        registerNameOf(store->getPointerOperand()) != registerName) {
      return false;
    }
    uint64_t storedBytes =
        storeSizeOf(store->getValueOperand()->getType());
    return storedBytes != 0 && storedBytes >= fullWidth;
  }

  // 标准外部调用是否会在不读取 registerName 的前提下把它 clobber 掉。
  // 未知原型、变参调用、非默认调用约定都按“可能读”保守处理。
  // 逻辑本体在文件级 externalCallClobbersWithoutReadingInfo，与
  // computeCalleeClobberInfo 的 MustOverwrite 前向检查共用。
  bool externalCallClobbersWithoutReading(const llvm::CallBase &call,
                                          llvm::StringRef registerName) const {
    if (externalCallClobbersWithoutReadingInfo(call, registerName, Options)) {
      return true;
    }
    // 调用点提示补证：静态表见变参原型即保守拒绝，但用户已显式给出该
    // 调用点的整型变参个数时，可按 SysV GP 寄存器槽证明 registerName
    // 不在本次调用读取的实参槽内（fixedGP + varargInt <= argIndex），
    // 故必被 clobber 而不被读。RAX 绝不放行：SysV 变参调用必读 AL
    // 作为 XMM 实参个数。
    if (Options.CallsiteHints.empty() ||
        !isStandardExternalClobberCall(call) || registerName == "RAX") {
      return false;
    }
    int argIndex = gpArgIndex(registerName);
    if (argIndex < 0) {
      return false;
    }
    const NativeCallsiteHint *hint =
        findNativeCallsiteHint(call, Options.CallsiteHints);
    if (hint == nullptr || !hint->VarArgIntArgs.has_value()) {
      return false;
    }
    const llvm::Function *callee = call.getCalledFunction();
    if (callee == nullptr) {
      return false;
    }
    const NativeExternalPrototype *proto =
        lookupPadExternalPrototype(Options, callee->getName());
    if (proto == nullptr || !proto->VarArg || !proto->ParamSlots.empty() ||
        (!proto->CallingConvention.empty() &&
         proto->CallingConvention != "sysv" &&
         proto->CallingConvention != "cdecl")) {
      return false;
    }
    uint64_t fixedGP = 0;
    if (!proto->TypedParams.empty()) {
      if (proto->TypedParams.size() != proto->FixedArgs) {
        return false;
      }
      for (const NativeExternalPrototype::ValueType type :
           proto->TypedParams) {
        switch (type) {
        case NativeExternalPrototype::ValueType::Float:
        case NativeExternalPrototype::ValueType::Double:
          break;
        case NativeExternalPrototype::ValueType::I32:
        case NativeExternalPrototype::ValueType::I64:
        case NativeExternalPrototype::ValueType::PointerSized:
        case NativeExternalPrototype::ValueType::I8:
          ++fixedGP;
          break;
        default:
          return false;
        }
      }
    } else {
      fixedGP = proto->FixedArgs;
    }
    return fixedGP + static_cast<uint64_t>(*hint->VarArgIntArgs) <=
           static_cast<uint64_t>(argIndex);
  }

  static uint64_t maskForBits(uint64_t bitOffset, uint64_t width) {
    if (bitOffset >= 64 || width == 0) {
      return 0;
    }
    uint64_t clamped = std::min<uint64_t>(width, 64 - bitOffset);
    uint64_t mask = 0;
    for (uint64_t i = 0; i < clamped; ++i) {
      mask |= uint64_t{1} << (bitOffset + i);
    }
    return mask;
  }

  // 无寄存器读的纯叶内部函数：非声明、无非 helper 调用（含间接调用）、
  // 无 InlineAsm、指令数 <= 1024，且没有任何对 registerName 的读。
  // 仅此类叶内部调用可以被 isRegisterDeadAfter 穿透继续扫描。判定结果
  // 按 (callee, registerName) 缓存，避免同一叶函数被反复全量扫描。
  bool isLeafInternalWithoutRegisterRead(const llvm::Function &callee,
                                         llvm::StringRef registerName) {
    auto cacheKey = std::make_pair(&callee, registerName.str());
    auto cached = LeafWithoutRegReadCache.find(cacheKey);
    if (cached != LeafWithoutRegReadCache.end()) {
      return cached->second;
    }
    bool result = isLeafInternalWithoutRegisterReadUncached(callee,
                                                            registerName);
    LeafWithoutRegReadCache.emplace(std::move(cacheKey), result);
    return result;
  }

  bool isLeafInternalWithoutRegisterReadUncached(
      const llvm::Function &callee, llvm::StringRef registerName) {
    if (callee.isDeclaration() || callee.empty()) {
      return false;
    }
    size_t count = 0;
    for (const llvm::Instruction &inst : llvm::instructions(callee)) {
      if (++count > 1024) {
        return false;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (isRegisterGlobal(load->getPointerOperand()) &&
            registerNameOf(load->getPointerOperand()) == registerName) {
          return false;
        }
        continue;
      }
      if (auto *rmw = llvm::dyn_cast<llvm::AtomicRMWInst>(&inst)) {
        if (isRegisterGlobal(rmw->getPointerOperand()) &&
            registerNameOf(rmw->getPointerOperand()) == registerName) {
          return false;
        }
        continue;
      }
      if (auto *cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&inst)) {
        if (isRegisterGlobal(cmpxchg->getPointerOperand()) &&
            registerNameOf(cmpxchg->getPointerOperand()) == registerName) {
          return false;
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (call->isInlineAsm()) {
        return false;
      }
      if (!isLifterHelper(*call)) {
        return false;
      }
      const llvm::Function *called = call->getCalledFunction();
      if (called != nullptr &&
          called->getName().starts_with("notdec.partial_read.") &&
          !call->arg_empty() &&
          isRegisterGlobal(call->getArgOperand(0)) &&
          registerNameOf(call->getArgOperand(0)) == registerName) {
        return false;
      }
      if (helperCallTouchesRegister(*call, registerName)) {
        return false;
      }
    }
    return true;
  }

  // pop 出来的值在后续所有前向路径上是否在第一次被读之前就被全宽覆写、
  // 被不读它的标准外部调用 clobber、被已知 MustOverwriteBeforeRead 的内部
  // 调用覆写、被 NoReadBeforeOverwrite 的内部调用穿透后继续验证调用后
  // 路径，或到达 ret。按位掩码跟踪部分覆写，UnreachableInst 视为安全
  // 终结；有界 full-block visited 迭代 worklist 正确处理无读循环。
  // ignoredReads 中的 load 视为已被消除的读而跳过。
  // RequireLocalOverwriteOnly（callee-saved 目标用）：只有本地全宽覆写
  // 才算死亡依据，非 helper 调用、ret 与 unreachable 都保守拒绝——绝不把
  // 外部 clobber 或 ret 当成 callee-saved 死亡依据。
  bool isRegisterDeadAfter(
      llvm::StoreInst &popStore, llvm::StringRef registerName,
      const llvm::SmallPtrSetImpl<const llvm::LoadInst *> *ignoredReads =
          nullptr,
      bool RequireLocalOverwriteOnly = false) {
    constexpr size_t MaxDeadBlocks = 1024;
    constexpr size_t MaxDeadInsts = 131072;
    const uint64_t fullWidth =
        storeSizeOf(popStore.getValueOperand()->getType());
    if (fullWidth == 0) {
      return false;
    }
    const uint64_t fullMask =
        fullWidth >= 8 ? ~uint64_t{0}
                       : maskForBits(0, fullWidth * 8);
    struct WorkItem {
      llvm::BasicBlock *Block = nullptr;
      llvm::Instruction *Start = nullptr;
      bool FullBlock = false;
    };
    std::vector<WorkItem> work;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visited;
    work.push_back({popStore.getParent(), popStore.getNextNode(), false});
    size_t scanned = 0;
    while (!work.empty()) {
      WorkItem item = work.back();
      work.pop_back();
      if (item.Block == nullptr) {
        return false;
      }
      if (item.FullBlock) {
        if (!visited.insert(item.Block).second) {
          continue;
        }
        if (visited.size() > MaxDeadBlocks) {
          return false;
        }
      }
      uint64_t overwrittenMask = 0;
      llvm::Instruction *inst =
          item.FullBlock ? &item.Block->front() : item.Start;
      bool terminatedPath = false;
      for (; inst != nullptr; inst = inst->getNextNode()) {
        if (++scanned > MaxDeadInsts) {
          return false;
        }
        if (llvm::isa<llvm::UnreachableInst>(inst)) {
          if (RequireLocalOverwriteOnly) {
            return false;
          }
          terminatedPath = true;
          break;
        }
        if (registerFullyOverwritten(*inst, registerName, fullWidth)) {
          terminatedPath = true;
          break;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
          if (isRegisterGlobal(load->getPointerOperand()) &&
              registerNameOf(load->getPointerOperand()) == registerName &&
              !(ignoredReads != nullptr &&
                ignoredReads->count(load) != 0)) {
            return false;
          }
          continue;
        }
        if (auto *rmw = llvm::dyn_cast<llvm::AtomicRMWInst>(inst)) {
          if (isRegisterGlobal(rmw->getPointerOperand()) &&
              registerNameOf(rmw->getPointerOperand()) == registerName) {
            return false;
          }
          continue;
        }
        if (auto *cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(inst)) {
          if (isRegisterGlobal(cmpxchg->getPointerOperand()) &&
              registerNameOf(cmpxchg->getPointerOperand()) == registerName) {
            return false;
          }
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
          const llvm::Function *calledFn = call->getCalledFunction();
          bool isPartialWrite =
              calledFn != nullptr &&
              calledFn->getName().starts_with("notdec.partial_write.");
          if (isPartialWrite) {
            auto parsed = parseNativeRegisterPartialWrite(*call);
            if (!parsed || parsed->Global == nullptr ||
                !isRegisterGlobal(parsed->Global) ||
                parsed->FullWidth != 64 || parsed->BitOffset > 64 ||
                parsed->WriteWidth == 0 ||
                parsed->WriteWidth > 64 - parsed->BitOffset ||
                parsed->Value == nullptr ||
                !parsed->Value->getType()->isIntegerTy(
                    parsed->WriteWidth)) {
              return false;
            }
            if (registerNameOf(parsed->Global) == registerName) {
              if (parsed->BitOffset < 64) {
                overwrittenMask |= maskForBits(parsed->BitOffset,
                                               parsed->WriteWidth);
              }
              if (overwrittenMask == fullMask) {
                terminatedPath = true;
                break;
              }
            }
            continue;
          }
          bool isPartialRead =
              calledFn != nullptr &&
              calledFn->getName().starts_with("notdec.partial_read.");
          if (isPartialRead) {
            auto parsed = parseNativeRegisterPartialRead(*call);
            if (!parsed || parsed->Global == nullptr ||
                !isRegisterGlobal(parsed->Global) ||
                parsed->FullWidth != 64 || parsed->BitOffset > 64 ||
                parsed->ReadWidth == 0 ||
                parsed->ReadWidth > 64 - parsed->BitOffset ||
                !call->getType()->isIntegerTy(parsed->ReadWidth)) {
              return false;
            }
            if (registerNameOf(parsed->Global) == registerName) {
              uint64_t readMask =
                  maskForBits(parsed->BitOffset, parsed->ReadWidth);
              if ((readMask & ~overwrittenMask) != 0) {
                return false;
              }
            }
            continue;
          }
          if (isLifterHelper(*call)) {
            if (helperCallTouchesRegister(*call, registerName)) {
              return false;
            }
            continue;
          }
          if (RequireLocalOverwriteOnly) {
            if (isTerminatingNoReturnExternalCall(*call) &&
                CalleeSaved.count(registerName.str()) != 0 &&
                gpArgIndex(registerName) < 0) {
              terminatedPath = true;
              break;
            }
            return false;
          }
          if (calledFn != nullptr &&
              isLeafInternalWithoutRegisterRead(*calledFn, registerName)) {
            continue;
          }
          if (externalCallClobbersWithoutReading(*call, registerName)) {
            terminatedPath = true;
            break;
          }
          if (calledFn != nullptr && !calledFn->isDeclaration()) {
            uint16_t mustBit = mustOverwriteRegisterBit(registerName);
            auto found =
                mustBit != 0 ? ClobberInfo.find(calledFn) : ClobberInfo.end();
            if (found != ClobberInfo.end()) {
              if ((found->second.MustOverwriteBeforeRead & mustBit) != 0) {
                terminatedPath = true;
                break;
              }
              if ((found->second.NoReadBeforeOverwrite & mustBit) != 0) {
                // callee 只保证不读该寄存器（可能未覆写直接早退），不能
                // 当作路径终结：继续扫描调用返回后的 caller 路径。
                continue;
              }
            }
          }
          return false;
        }
        if (llvm::isa<llvm::ReturnInst>(inst)) {
          if (RequireLocalOverwriteOnly ||
              !isClobberEligibleRegister(registerName)) {
            return false;
          }
          terminatedPath = true;
          break;
        }
        if (inst->isTerminator()) {
          if (inst->getNumSuccessors() == 0) {
            return false;
          }
          for (unsigned successor = 0;
               successor < inst->getNumSuccessors(); ++successor) {
            work.push_back(
                {inst->getSuccessor(successor), nullptr, true});
          }
          terminatedPath = true;
          break;
        }
      }
      if (!terminatedPath) {
        return false;
      }
    }
    return true;
  }

  bool intToPtrOnlyMemoryPointer(const llvm::IntToPtrInst &integer) const {
    for (const llvm::User *user : integer.users()) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->getPointerOperand() != &integer) {
          return false;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getPointerOperand() != &integer) {
          return false;
        }
        continue;
      }
      return false;
    }
    return true;
  }

  bool outgoingUseAllowed(const llvm::Instruction &inst, unsigned operandIndex,
                          const llvm::Value *operand,
                          const ValueDeltaMap &deltas) const {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (operandIndex == llvm::StoreInst::getPointerOperandIndex()) {
        return false;
      }
      // outgoing 区里的值只能写回 @RSP；写到别的内存就是把地址/值存出去。
      return isStackPointerValue(store->getPointerOperand());
    }
    if (llvm::isa<llvm::LoadInst>(inst)) {
      return false;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::Add:
        return llvm::isa<llvm::ConstantInt>(
            binary->getOperand(1 - operandIndex));
      case llvm::Instruction::Sub:
        return operandIndex == 0 &&
               llvm::isa<llvm::ConstantInt>(binary->getOperand(1));
      case llvm::Instruction::LShr: {
        if (operandIndex != 0) {
          return false;
        }
        auto *amount =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        return amount != nullptr && amount->getZExtValue() >= 56;
      }
      case llvm::Instruction::And: {
        auto *mask = llvm::dyn_cast<llvm::ConstantInt>(
            binary->getOperand(1 - operandIndex));
        return mask != nullptr && mask->getZExtValue() <= 0xff;
      }
      default:
        return false;
      }
    }
    if (llvm::isa<llvm::ICmpInst>(inst)) {
      return true;
    }
    if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(&inst)) {
      return trunc->getType()->getIntegerBitWidth() <= 8;
    }
    if (auto *integer = llvm::dyn_cast<llvm::IntToPtrInst>(&inst)) {
      return intToPtrOnlyMemoryPointer(*integer);
    }
    (void)operand;
    (void)deltas;
    return false;
  }

  bool outgoingOperandsAreContained(const llvm::Instruction &inst,
                                    const ValueDeltaMap &deltas) const {
    for (unsigned index = 0; index < inst.getNumOperands(); ++index) {
      std::optional<int64_t> delta = deltaOf(deltas, inst.getOperand(index));
      if (!delta || *delta >= 0) {
        continue;
      }
      if (!outgoingUseAllowed(inst, index, inst.getOperand(index), deltas)) {
        return false;
      }
    }
    return true;
  }

  // 回收扫描里的 SP 派生值（任意 delta 符号）不得逃逸：只允许 @RSP 的
  // 值操作数、pop load 指针、常量 add/sub、仅作访存指针的 inttoptr 与
  // 标志位运算。任何 store 到非 @RSP/内存、helper/普通调用实参等一律
  // 保守拒绝。
  bool trackedSpanOperandsContained(const llvm::Instruction &inst,
                                    const ValueDeltaMap &deltas) const {
    for (unsigned index = 0; index < inst.getNumOperands(); ++index) {
      std::optional<int64_t> delta = deltaOf(deltas, inst.getOperand(index));
      if (!delta) {
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (index == llvm::StoreInst::getPointerOperandIndex()) {
          return false;
        }
        if (!isStackPointerValue(store->getPointerOperand())) {
          return false;
        }
        continue;
      }
      if (llvm::isa<llvm::LoadInst>(&inst)) {
        if (index == llvm::LoadInst::getPointerOperandIndex()) {
          continue;
        }
        return false;
      }
      if (llvm::isa<llvm::ICmpInst>(&inst)) {
        continue;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
        switch (binary->getOpcode()) {
        case llvm::Instruction::Add:
          if (llvm::isa<llvm::ConstantInt>(
                  binary->getOperand(1 - index))) {
            continue;
          }
          return false;
        case llvm::Instruction::Sub:
          if (index == 0 &&
              llvm::isa<llvm::ConstantInt>(binary->getOperand(1))) {
            continue;
          }
          return false;
        case llvm::Instruction::LShr: {
          if (index != 0) {
            return false;
          }
          auto *amount =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
          if (amount != nullptr && amount->getZExtValue() >= 56) {
            continue;
          }
          return false;
        }
        case llvm::Instruction::And: {
          auto *mask = llvm::dyn_cast<llvm::ConstantInt>(
              binary->getOperand(1 - index));
          if (mask != nullptr && mask->getZExtValue() <= 0xff) {
            continue;
          }
          return false;
        }
        default:
          return false;
        }
      }
      if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(&inst)) {
        if (trunc->getType()->getIntegerBitWidth() <= 8) {
          continue;
        }
        return false;
      }
      if (auto *integer = llvm::dyn_cast<llvm::IntToPtrInst>(&inst)) {
        if (intToPtrOnlyMemoryPointer(*integer)) {
          continue;
        }
        return false;
      }
      return false;
    }
    return true;
  }

  // 动态 SP 下补位/回收扫描完成后的旧 outgoing 槽读槽护栏：从回收完成
  // 的 @RSP 更新指令之后开始，沿 CFG 以 (block, postDelta) 状态去重追踪
  // postDelta（回收完成后的局部 SP 相对偏移），同时维护指针偏移表
  // ptrDeltas（IntToPtr / 常量 GEP / BitCast / AddrSpaceCast）与未知 SP
  // 派生值集合 taintedUnknownSp。旧 outgoing 区为 [-totalReclaim, 0)，
  // 补位槽为 [padSlotLow, padSlotHigh)（默认 [-8, 0)）。命中旧区
  // LoadInst/原子访存、旧区地址逃逸，或动态 SP 下未知 SP 改写/预算溢出时
  // 返回 true（拒绝该候选）；显式全宽覆写补位槽、postDelta==0 处的非
  // helper call（返回地址覆写补位槽）与 ret/unreachable 视为安全路径终止。
  bool hasPostReclaimOutgoingSlotRead(
      llvm::Instruction *reclaimEndInst, int64_t totalReclaim,
      bool dynamicStack, const ValueDeltaMap *initialDeltas = nullptr,
      const PtrDeltaMap *initialPtrDeltas = nullptr,
      int64_t padSlotLow = -8, int64_t padSlotHigh = 0) {
    if (reclaimEndInst == nullptr || totalReclaim <= 0) {
      return false;
    }
    const int64_t rangeLow = -totalReclaim;
    constexpr size_t MaxBlocks = 64;
    constexpr size_t MaxInsts = 4096;
    struct Env {
      ValueDeltaMap Deltas;
      PtrDeltaMap PtrDeltas;
      std::set<const llvm::Value *> Tainted;
    };
    auto valueDelta = [](const ValueDeltaMap &map,
                         const llvm::Value *value) -> std::optional<int64_t> {
      if (value == nullptr) {
        return std::nullopt;
      }
      auto found = map.find(value);
      if (found == map.end()) {
        return std::nullopt;
      }
      return found->second;
    };
    auto inOutgoingRange = [&](int64_t offset) {
      return offset >= rangeLow && offset < 0;
    };
    auto mergeEnv = [&](Env &target, const Env &source) {
      bool changed = false;
      auto markTainted = [&](const llvm::Value *value) {
        if (value == nullptr) {
          return;
        }
        if (target.Tainted.insert(value).second) {
          changed = true;
        }
        if (target.Deltas.erase(value) != 0) {
          changed = true;
        }
        if (target.PtrDeltas.erase(value) != 0) {
          changed = true;
        }
      };
      for (const llvm::Value *value : source.Tainted) {
        markTainted(value);
      }
      for (const auto &entry : source.Deltas) {
        const llvm::Value *value = entry.first;
        if (target.Tainted.count(value) != 0) {
          continue;
        }
        if (target.PtrDeltas.count(value) != 0) {
          markTainted(value);
          continue;
        }
        auto found = target.Deltas.find(value);
        if (found == target.Deltas.end()) {
          target.Deltas[value] = entry.second;
          changed = true;
        } else if (found->second != entry.second) {
          markTainted(value);
        }
      }
      for (const auto &entry : source.PtrDeltas) {
        const llvm::Value *value = entry.first;
        if (target.Tainted.count(value) != 0) {
          continue;
        }
        if (target.Deltas.count(value) != 0) {
          markTainted(value);
          continue;
        }
        auto found = target.PtrDeltas.find(value);
        if (found == target.PtrDeltas.end()) {
          target.PtrDeltas[value] = entry.second;
          changed = true;
        } else if (found->second != entry.second) {
          markTainted(value);
        }
      }
      return changed;
    };
    using StateKey = std::pair<llvm::BasicBlock *, int64_t>;
    std::map<StateKey, Env> stateEnvs;
    std::set<StateKey> pending;
    std::vector<StateKey> work;
    bool overflow = false;
    size_t instCount = 0;
    auto enqueueState = [&](llvm::BasicBlock *block, int64_t postDelta,
                            const Env &env) {
      if (block == nullptr || overflow) {
        return;
      }
      StateKey key(block, postDelta);
      auto found = stateEnvs.find(key);
      if (found == stateEnvs.end()) {
        if (stateEnvs.size() + 1 > MaxBlocks) {
          overflow = true;
          return;
        }
        stateEnvs.emplace(key, env);
        if (pending.insert(key).second) {
          work.push_back(key);
        }
        return;
      }
      if (mergeEnv(found->second, env)) {
        if (pending.insert(key).second) {
          work.push_back(key);
        }
      }
    };
    auto scanBlock = [&](llvm::BasicBlock *block, llvm::Instruction *startInst,
                         int64_t entryDelta, Env env) -> bool {
      (void)block;
      int64_t postDelta = entryDelta;
      bool stopped = false;
      auto markTainted = [&](const llvm::Value *value) {
        if (value == nullptr) {
          return;
        }
        env.Tainted.insert(value);
        env.Deltas.erase(value);
        env.PtrDeltas.erase(value);
      };
      auto operandsConsumeSpValue = [&](const llvm::Instruction &inst) {
        for (unsigned index = 0; index < inst.getNumOperands(); ++index) {
          const llvm::Value *operand = inst.getOperand(index);
          if (env.Tainted.count(operand) != 0) {
            return true;
          }
          if (auto delta = valueDelta(env.Deltas, operand);
              delta && inOutgoingRange(*delta)) {
            return true;
          }
          if (auto delta = valueDelta(env.PtrDeltas, operand);
              delta && inOutgoingRange(*delta)) {
            return true;
          }
        }
        return false;
      };
      for (llvm::Instruction *inst = startInst; inst != nullptr;
           inst = inst->getNextNode()) {
        if (++instCount > MaxInsts) {
          overflow = true;
          return false;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
          const llvm::Value *pointer = load->getPointerOperand();
          if (isStackPointerValue(pointer)) {
            if (load->getType()->isIntegerTy(64) &&
                env.Tainted.count(load) == 0) {
              env.Deltas[load] = postDelta;
            }
            continue;
          }
          if (env.Tainted.count(pointer) != 0) {
            return true;
          }
          if (auto offset = valueDelta(env.PtrDeltas, pointer)) {
            uint64_t loadBytes = storeSizeOf(load->getType());
            if (loadBytes == 0) {
              if (*offset < 0) {
                return true;
              }
            } else if (overlapsRange(*offset, loadBytes, rangeLow, 0)) {
              return true;
            }
          }
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
          const llvm::Value *pointer = store->getPointerOperand();
          const llvm::Value *value = store->getValueOperand();
          if (isStackPointerValue(pointer)) {
            std::optional<int64_t> next = valueDelta(env.Deltas, value);
            if (next) {
              postDelta = *next;
              continue;
            }
            if (dynamicStack) {
              return true;
            }
            continue;
          }
          if (env.Tainted.count(value) != 0) {
            return true;
          }
          if (auto delta = valueDelta(env.Deltas, value);
              delta && inOutgoingRange(*delta)) {
            return true;
          }
          if (auto delta = valueDelta(env.PtrDeltas, value);
              delta && inOutgoingRange(*delta)) {
            return true;
          }
          if (auto offset = valueDelta(env.PtrDeltas, pointer)) {
            uint64_t storeBytes = storeSizeOf(value->getType());
            if (!store->isVolatile() && !store->isAtomic() &&
                storeBytes >= 8 && *offset <= padSlotLow &&
                static_cast<__int128>(*offset) +
                        static_cast<__int128>(storeBytes) >=
                    static_cast<__int128>(padSlotHigh)) {
              stopped = true;
              break;
            }
          }
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
          if (isLifterHelper(*call)) {
            if (operandsConsumeSpValue(*call)) {
              return true;
            }
            continue;
          }
          if (operandsConsumeSpValue(*call)) {
            return true;
          }
          if (postDelta == 0) {
            stopped = true;
            break;
          }
          if (call->isTerminator()) {
            if (call->getNumSuccessors() == 0) {
              stopped = true;
              break;
            }
            for (unsigned successor = 0;
                 successor < call->getNumSuccessors(); ++successor) {
              enqueueState(call->getSuccessor(successor), postDelta, env);
            }
            return false;
          }
          continue;
        }
        if (llvm::isa<llvm::ReturnInst>(inst) ||
            llvm::isa<llvm::UnreachableInst>(inst)) {
          stopped = true;
          break;
        }
        if (auto *integer = llvm::dyn_cast<llvm::IntToPtrInst>(inst)) {
          const llvm::Value *operand = integer->getOperand(0);
          if (env.Tainted.count(operand) != 0) {
            markTainted(integer);
          } else if (env.Tainted.count(integer) == 0) {
            if (auto delta = valueDelta(env.Deltas, operand)) {
              env.PtrDeltas[integer] = *delta;
            }
          }
          continue;
        }
        if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(inst)) {
          const llvm::Value *base = gep->getPointerOperand();
          if (auto baseDelta = valueDelta(env.PtrDeltas, base)) {
            llvm::APInt byteOffset(
                Layout.getIndexSizeInBits(gep->getPointerAddressSpace()), 0);
            if (gep->accumulateConstantOffset(Layout, byteOffset) &&
                byteOffset.getBitWidth() <= 64) {
              int64_t addend = byteOffset.getSExtValue();
              __int128 sum = static_cast<__int128>(*baseDelta) +
                             static_cast<__int128>(addend);
              if (env.Tainted.count(gep) == 0 &&
                  sum >= static_cast<__int128>(
                             std::numeric_limits<int64_t>::min()) &&
                  sum <= static_cast<__int128>(
                             std::numeric_limits<int64_t>::max())) {
                env.PtrDeltas[gep] = static_cast<int64_t>(sum);
              } else {
                markTainted(gep);
              }
            } else {
              markTainted(gep);
            }
          } else if (env.Tainted.count(base) != 0 ||
                     valueDelta(env.Deltas, base).has_value()) {
            markTainted(gep);
          }
          continue;
        }
        if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(inst)) {
          const llvm::Value *operand = cast->getOperand(0);
          if (auto delta = valueDelta(env.PtrDeltas, operand)) {
            if (env.Tainted.count(cast) == 0) {
              env.PtrDeltas[cast] = *delta;
            }
          } else if (env.Tainted.count(operand) != 0) {
            markTainted(cast);
          } else if (auto delta = valueDelta(env.Deltas, operand)) {
            if (cast->getType()->isIntegerTy(64)) {
              if (env.Tainted.count(cast) == 0) {
                env.Deltas[cast] = *delta;
              }
            } else {
              markTainted(cast);
            }
          }
          continue;
        }
        if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(inst)) {
          const llvm::Value *operand = cast->getOperand(0);
          if (auto delta = valueDelta(env.PtrDeltas, operand)) {
            if (env.Tainted.count(cast) == 0) {
              env.PtrDeltas[cast] = *delta;
            }
          } else if (env.Tainted.count(operand) != 0) {
            markTainted(cast);
          }
          continue;
        }
        if (auto *phi = llvm::dyn_cast<llvm::PHINode>(inst)) {
          bool consumesSp = false;
          for (const llvm::Value *incoming : phi->incoming_values()) {
            if (env.Tainted.count(incoming) != 0 ||
                valueDelta(env.Deltas, incoming).has_value() ||
                valueDelta(env.PtrDeltas, incoming).has_value()) {
              consumesSp = true;
              break;
            }
          }
          if (consumesSp) {
            markTainted(phi);
          }
          continue;
        }
        if (auto *select = llvm::dyn_cast<llvm::SelectInst>(inst)) {
          bool consumesSp = false;
          for (unsigned index = 0; index < select->getNumOperands();
               ++index) {
            const llvm::Value *operand = select->getOperand(index);
            if (env.Tainted.count(operand) != 0 ||
                valueDelta(env.Deltas, operand).has_value() ||
                valueDelta(env.PtrDeltas, operand).has_value()) {
              consumesSp = true;
              break;
            }
          }
          if (consumesSp) {
            markTainted(select);
          }
          continue;
        }
        if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst)) {
          if (env.Tainted.count(inst) == 0) {
            if (std::optional<int64_t> next =
                    constantAddSubDelta(env.Deltas, *inst)) {
              env.Deltas[inst] = *next;
              continue;
            }
          }
          bool flagOnly = false;
          if (binary->getOpcode() == llvm::Instruction::LShr) {
            if (auto *amount = llvm::dyn_cast<llvm::ConstantInt>(
                    binary->getOperand(1));
                amount != nullptr && amount->getZExtValue() >= 56) {
              flagOnly = true;
            }
          } else if (binary->getOpcode() == llvm::Instruction::And) {
            for (unsigned index = 0; index < 2; ++index) {
              if (auto *mask = llvm::dyn_cast<llvm::ConstantInt>(
                      binary->getOperand(index));
                  mask != nullptr && mask->getZExtValue() <= 0xff) {
                flagOnly = true;
              }
            }
          }
          if (!flagOnly) {
            bool consumesSp = false;
            for (unsigned index = 0; index < binary->getNumOperands();
                 ++index) {
              const llvm::Value *operand = binary->getOperand(index);
              if (env.Tainted.count(operand) != 0 ||
                  valueDelta(env.Deltas, operand).has_value() ||
                  valueDelta(env.PtrDeltas, operand).has_value()) {
                consumesSp = true;
                break;
              }
            }
            if (consumesSp) {
              markTainted(binary);
            }
          }
          continue;
        }
        if (llvm::isa<llvm::ICmpInst>(inst)) {
          continue;
        }
        if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(inst)) {
          if (trunc->getType()->getIntegerBitWidth() <= 8) {
            continue;
          }
        }
        if (auto *rmw = llvm::dyn_cast<llvm::AtomicRMWInst>(inst)) {
          const llvm::Value *pointer = rmw->getPointerOperand();
          if (env.Tainted.count(pointer) != 0) {
            return true;
          }
          if (auto offset = valueDelta(env.PtrDeltas, pointer)) {
            uint64_t accessBytes = storeSizeOf(rmw->getValOperand()->getType());
            if (accessBytes == 0) {
              if (*offset < 0) {
                return true;
              }
            } else if (overlapsRange(*offset, accessBytes, rangeLow, 0)) {
              return true;
            }
          }
          if (env.Tainted.count(rmw->getValOperand()) != 0) {
            return true;
          }
          continue;
        }
        if (auto *cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(inst)) {
          const llvm::Value *pointer = cmpxchg->getPointerOperand();
          if (env.Tainted.count(pointer) != 0) {
            return true;
          }
          if (auto offset = valueDelta(env.PtrDeltas, pointer)) {
            uint64_t accessBytes =
                storeSizeOf(cmpxchg->getCompareOperand()->getType());
            if (accessBytes == 0) {
              if (*offset < 0) {
                return true;
              }
            } else if (overlapsRange(*offset, accessBytes, rangeLow, 0)) {
              return true;
            }
          }
          if (env.Tainted.count(cmpxchg->getNewValOperand()) != 0) {
            return true;
          }
          continue;
        }
        if (inst->isTerminator()) {
          if (inst->getNumSuccessors() == 0) {
            stopped = true;
            break;
          }
          for (unsigned successor = 0; successor < inst->getNumSuccessors();
               ++successor) {
            enqueueState(inst->getSuccessor(successor), postDelta, env);
          }
          return false;
        }
        bool consumesSp = false;
        for (unsigned index = 0; index < inst->getNumOperands(); ++index) {
          const llvm::Value *operand = inst->getOperand(index);
          if (env.Tainted.count(operand) != 0 ||
              valueDelta(env.Deltas, operand).has_value() ||
              valueDelta(env.PtrDeltas, operand).has_value()) {
            consumesSp = true;
            break;
          }
        }
        if (consumesSp) {
          markTainted(inst);
        }
      }
      (void)stopped;
      return false;
    };
    llvm::BasicBlock *startBlock = reclaimEndInst->getParent();
    llvm::Instruction *startInst = reclaimEndInst->getNextNode();
    if (startBlock == nullptr || startInst == nullptr) {
      return false;
    }
    Env initial;
    if (initialDeltas != nullptr) {
      for (const auto &entry : *initialDeltas) {
        initial.Deltas[entry.first] = entry.second;
      }
    }
    if (initialPtrDeltas != nullptr) {
      for (const auto &entry : *initialPtrDeltas) {
        if (initial.Deltas.erase(entry.first) != 0) {
          initial.Tainted.insert(entry.first);
          continue;
        }
        initial.PtrDeltas[entry.first] = entry.second;
      }
    }
    if (scanBlock(startBlock, startInst, 0, initial)) {
      return true;
    }
    if (overflow) {
      return dynamicStack;
    }
    while (!work.empty()) {
      StateKey key = work.back();
      work.pop_back();
      pending.erase(key);
      auto found = stateEnvs.find(key);
      if (found == stateEnvs.end()) {
        continue;
      }
      Env env = found->second;
      if (scanBlock(key.first, &key.first->front(), key.second, env)) {
        return true;
      }
      if (overflow) {
        return dynamicStack;
      }
    }
    return false;
  }

  // padStore 的值是否能不经同槽完整覆写到达 load：优先从 padStore
  // 做前向有界精确搜索，超预算时回退既有的反向有界搜索。
  // 前向有效路径遇到同槽 >=8B 的非 volatile/非 atomic StoreInst（含
  // 循环回到块首后再次执行的 &padStore 自身）即截断；队列清空未见
  // &load 则严格证明不可达；超块/指令预算时才回退反向搜索，反向在
  // 预算内证明不可达返回 false，否则保守返回 true。
  bool canStoreReachLoadWithoutOverwrite(
      llvm::StoreInst &padStore, const NativeStackAddress &slot,
      llvm::LoadInst &load) {
    enum class ReachResult { Reachable, Unreachable, BudgetExceeded };
    struct WorkItem {
      llvm::BasicBlock *Block = nullptr;
      llvm::Instruction *Stop = nullptr;
      bool FullBlock = false;
    };
    constexpr size_t MaxBlocks = 256;
    constexpr size_t MaxInsts = 32768;
    auto isSameSlotFullOverwrite = [&](llvm::StoreInst *store) {
      if (store == nullptr || store->isVolatile() || store->isAtomic()) {
        return false;
      }
      std::optional<NativeStackAddress> address =
          Addresses.addressForPointer(store->getPointerOperand());
      return address && *address == slot &&
             storeSizeOf(store->getValueOperand()->getType()) >= 8;
    };
    auto forwardSearch = [&]() -> ReachResult {
      std::vector<WorkItem> work;
      llvm::SmallPtrSet<llvm::BasicBlock *, 32> visited;
      work.push_back({padStore.getParent(), padStore.getNextNode(), false});
      size_t scanned = 0;
      while (!work.empty()) {
        WorkItem item = work.back();
        work.pop_back();
        if (item.FullBlock) {
          if (!visited.insert(item.Block).second) {
            continue;
          }
          if (visited.size() > MaxBlocks) {
            return ReachResult::BudgetExceeded;
          }
        }
        llvm::Instruction *inst =
            item.FullBlock ? &item.Block->front() : item.Stop;
        bool blocked = false;
        for (; inst != nullptr; inst = inst->getNextNode()) {
          if (++scanned > MaxInsts) {
            return ReachResult::BudgetExceeded;
          }
          if (inst == &load) {
            return ReachResult::Reachable;
          }
          if (isSameSlotFullOverwrite(
                  llvm::dyn_cast<llvm::StoreInst>(inst))) {
            blocked = true;
            break;
          }
        }
        if (blocked) {
          continue;
        }
        llvm::Instruction *terminator = item.Block->getTerminator();
        for (unsigned successor = 0; successor < terminator->getNumSuccessors();
             ++successor) {
          work.push_back(
              {terminator->getSuccessor(successor), nullptr, true});
        }
      }
      return ReachResult::Unreachable;
    };
    auto reverseSearch = [&]() -> ReachResult {
      std::vector<WorkItem> work;
      llvm::SmallPtrSet<llvm::BasicBlock *, 32> visited;
      work.push_back({load.getParent(), load.getPrevNode(), false});
      size_t scanned = 0;
      while (!work.empty()) {
        WorkItem item = work.back();
        work.pop_back();
        if (item.Block == nullptr) {
          return ReachResult::Reachable;
        }
        if (item.FullBlock) {
          if (!visited.insert(item.Block).second) {
            continue;
          }
          if (visited.size() > MaxBlocks) {
            return ReachResult::BudgetExceeded;
          }
        }
        llvm::Instruction *inst =
            item.FullBlock ? item.Block->getTerminator() : item.Stop;
        bool blocked = false;
        for (; inst != nullptr; inst = inst->getPrevNode()) {
          if (++scanned > MaxInsts) {
            return ReachResult::BudgetExceeded;
          }
          if (inst == &padStore) {
            return ReachResult::Reachable;
          }
          if (isSameSlotFullOverwrite(
                  llvm::dyn_cast<llvm::StoreInst>(inst)) &&
              inst != &padStore) {
            blocked = true;
            break;
          }
        }
        if (blocked) {
          continue;
        }
        if (llvm::pred_empty(item.Block)) {
          continue;
        }
        for (llvm::BasicBlock *predecessor : llvm::predecessors(item.Block)) {
          work.push_back({predecessor, nullptr, true});
        }
      }
      return ReachResult::Unreachable;
    };
    ReachResult forward = forwardSearch();
    if (forward != ReachResult::BudgetExceeded) {
      return forward == ReachResult::Reachable;
    }
    return reverseSearch() != ReachResult::Unreachable;
  }

  bool slotHasOnlyVerifiedReaders(
      llvm::StoreInst &padStore,
      const llvm::SmallPtrSetImpl<llvm::LoadInst *> &verified) {
    std::optional<NativeStackAddress> sp =
        Addresses.stackPointerBefore(padStore);
    if (!sp) {
      return true;
    }
    auto found = LoadsBySlot.find(slotKey(*sp));
    if (found == LoadsBySlot.end()) {
      return true;
    }
    for (llvm::LoadInst *load : found->second) {
      if (verified.count(load) != 0) {
        continue;
      }
      if (canStoreReachLoadWithoutOverwrite(padStore, *sp, *load)) {
        return false;
      }
    }
    return true;
  }

  struct CandPush {
    llvm::StoreInst *Store = nullptr;
    llvm::LoadInst *Load = nullptr;
    std::string Register;
    ValueDeltaMap Shifted;
    bool RequireKnownCalleeD = false;
  };

  struct CandPop {
    llvm::LoadInst *Load = nullptr;
    llvm::StoreInst *RegStore = nullptr;
    std::string Register;
    int64_t Offset = 0;
  };

  bool isPendingClobberedStore(llvm::StoreInst *store) const {
    return std::find(PendingClobberedPushes.begin(),
                     PendingClobberedPushes.end(),
                     store) != PendingClobberedPushes.end();
  }

  bool validateClobberedPushCandidate(
      CandPush &cand,
      const llvm::SmallPtrSet<llvm::LoadInst *, 32> &trustedLoads,
      const llvm::SmallPtrSetImpl<const llvm::LoadInst *> *ignoredReads,
      const llvm::SmallPtrSetImpl<llvm::LoadInst *> *rejectedLoads =
          nullptr) {
    ValueDeltaMap shifted = cand.Shifted;
    llvm::SmallPtrSet<llvm::LoadInst *, 8> verified;
    ForwardLayoutOptions options;
    options.RequireKnownCalleeD = cand.RequireKnownCalleeD;
    options.TrustedReclaimLoads = &trustedLoads;
    options.RejectedReclaimLoads = rejectedLoads;
    options.IgnoredReads = ignoredReads;
    if (!validateForwardLayout(*cand.Store, shifted, verified, options)) {
      return false;
    }
    llvm::SmallPtrSet<llvm::LoadInst *, 32> verifiedForSlot;
    for (llvm::LoadInst *load : verified) {
      verifiedForSlot.insert(load);
    }
    for (llvm::LoadInst *load : trustedLoads) {
      verifiedForSlot.insert(load);
    }
    return slotHasOnlyVerifiedReaders(*cand.Store, verifiedForSlot);
  }

  // RequireKnownCalleeD 模式接受候选前的健全性确认：调用点提示钉死的 D 是
  // 精确知识，直接放行；已证 ExactUpperBound 的内部非变参 callee 也放行
  // padStoreCarriesLiveValue 检查；其余情形仍共用 identifyCallsitePads 的
  // 护栏：候选不能夹在传出实参之间，也不能装着 live 值。
  bool knownDHitAllowsPadStore(llvm::StoreInst &store) {
    llvm::CallBase *forwardCall = nullptr;
    for (llvm::Instruction *inst = store.getNextNode(); inst != nullptr;
         inst = inst->getNextNode()) {
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
          call != nullptr && !isLifterHelper(*call)) {
        forwardCall = call;
        break;
      }
      if (inst->isTerminator()) {
        break;
      }
    }
    if (forwardCall != nullptr &&
        hintedCallsiteStackBytes(*forwardCall, Options).has_value()) {
      return true;
    }
    bool exactInternalCallee = false;
    if (forwardCall != nullptr) {
      llvm::Function *callee = forwardCall->getCalledFunction();
      if (callee != nullptr && !callee->isDeclaration()) {
        auto found = CalleeInfo.find(callee);
        if (found != CalleeInfo.end() && found->second.ExactUpperBound) {
          exactInternalCallee = true;
        }
      }
    }
    if (!exactInternalCallee && padStoreCarriesLiveValue(&store)) {
      return false;
    }
    if (forwardCall != nullptr) {
      auto record = PushRecordByStore.find(&store);
      if (record != PushRecordByStore.end() &&
          hasPushAbovePadInOutgoingRun(
              *forwardCall, addressFromKey(record->second.Key))) {
        return false;
      }
    }
    return true;
  }

  // 补位 push 形态收集（不要求 hasPureExternalClobber，先做前向布局校验）。
  bool collectClobberedPushCandidate(
      llvm::StoreInst &store, const ValueDeltaMap &deltas,
      int64_t currentDelta, llvm::StoreInst *lastSPStore,
      std::optional<int64_t> lastSPStep, bool lastSPStoreCanPad,
      const llvm::SmallPtrSet<llvm::LoadInst *, 32> &trustedLoads,
      const llvm::SmallPtrSetImpl<llvm::LoadInst *> *rejectedLoads,
      std::vector<CandPush> &out) {
    if (PadPushSet.count(&store) != 0 ||
        CallsitePadPushes.count(&store) != 0 ||
        &store == ProloguePadPush || isPendingClobberedStore(&store)) {
      return false;
    }
    if (store.isVolatile() || store.isAtomic() ||
        storeSizeOf(store.getValueOperand()->getType()) != 8) {
      return false;
    }
    auto *integer =
        llvm::dyn_cast<llvm::IntToPtrInst>(store.getPointerOperand());
    if (integer == nullptr || !intToPtrOnlyMemoryPointer(*integer)) {
      return false;
    }
    std::optional<int64_t> addressDelta =
        deltaOf(deltas, integer->getOperand(0));
    if (!addressDelta || *addressDelta != currentDelta ||
        lastSPStore == nullptr || !lastSPStoreCanPad || !lastSPStep ||
        *lastSPStep != -8) {
      return false;
    }
    auto *value = llvm::dyn_cast<llvm::LoadInst>(store.getValueOperand());
    if (value == nullptr || value->getParent() != store.getParent() ||
        value->isVolatile() || value->isAtomic() ||
        !value->getType()->isIntegerTy(64) ||
        !isRegisterGlobal(value->getPointerOperand())) {
      return false;
    }
    std::string registerName = registerNameOf(value->getPointerOperand());
    if (registerName.empty() || registerName == SPName || !value->hasOneUse() ||
        *value->user_begin() != &store) {
      return false;
    }
    bool foundValue = false;
    for (llvm::Instruction *inst = &store; inst != nullptr;
         inst = inst->getPrevNode()) {
      if (inst == value) {
        foundValue = true;
        break;
      }
      if (instructionWritesRegister(*inst, registerName)) {
        return false;
      }
    }
    if (!foundValue) {
      return false;
    }
    int64_t prePushDelta = currentDelta + 8;
    CandPush cand;
    cand.Store = &store;
    cand.Load = value;
    cand.Register = registerName;
    for (const auto &entry : deltas) {
      cand.Shifted[entry.first] = entry.second - prePushDelta;
    }
    // 块内已知 D 调用点：要求前向每个调用都是 D 精确已知（内部函数 D，
    // 或调用点提示钉死的变参 D）且布局逐字节对齐。全局 SP 不可知
    // （动态 alloca/VLA）时必须走这条路；SP 已知时同样先试这条路，
    // 以便带显式 D 的变参调用点绕过全路径 clobber 限制（多路径到达
    // 的 push 可能同时有本地写与外部 clobber）。该模式不通过时仍可
    // 走 clobber 路径。
    {
      cand.RequireKnownCalleeD = true;
      if (validateClobberedPushCandidate(cand, trustedLoads, nullptr,
                                         rejectedLoads) &&
          knownDHitAllowsPadStore(store)) {
        out.push_back(cand);
        return true;
      }
      cand.RequireKnownCalleeD = false;
    }
    if (!isClobberCandidateForPush(registerName)) {
      return false;
    }
    if (!validateClobberedPushCandidate(cand, trustedLoads, nullptr,
                                        rejectedLoads)) {
      return false;
    }
    out.push_back(cand);
    return true;
  }

  // 16B x86_fp80 (long double) 栈槽：两条 8B push 分配 + fstpt 覆写低 10B。
  void identifyFp80DoublePushPads() {
    for (llvm::BasicBlock &block : F) {
      ValueDeltaMap deltas;
      std::optional<int64_t> currentDelta;
      std::optional<int64_t> lastSPStep;
      llvm::StoreInst *pendingHigh = nullptr;
      llvm::StoreInst *pendingLow = nullptr;
      int64_t d0 = 0;
      enum class Fp80State { None, ExpectLow, ExpectFp };
      Fp80State state = Fp80State::None;
      auto resetState = [&]() {
        state = Fp80State::None;
        pendingHigh = nullptr;
        pendingLow = nullptr;
      };
      auto isAlreadyTaken = [&](llvm::StoreInst *candidate) {
        return PadPushSet.count(candidate) != 0 ||
               CallsitePadPushes.count(candidate) != 0 ||
               candidate == ProloguePadPush ||
               isPendingClobberedStore(candidate);
      };
      // fp80 双 push 接受校验（同块与跨块路径共用）：对每个 fp80 store
      // 构造相对 d0 的 shifted deltas 并累加 verified，任一失败整体拒绝；
      // 全部通过才把两条 push 加入 PendingClobberedPushes 并维护擦除表。
      auto tryAcceptFp80 =
          [&](llvm::StoreInst *high, llvm::StoreInst *low,
              const std::vector<std::pair<llvm::StoreInst *, ValueDeltaMap>>
                  &fpEntries) -> bool {
        bool accepted = high != nullptr && low != nullptr && high != low &&
                        !isAlreadyTaken(high) && !isAlreadyTaken(low);
        if (accepted) {
          // 两条 push 的值若是 volatile/atomic/SP 寄存器 load，删除
          // store 会丢掉 volatile 读副作用或误判 SP 值，整体拒绝。
          for (llvm::StoreInst *taken : {high, low}) {
            if (auto *pushLoad = llvm::dyn_cast<llvm::LoadInst>(
                    taken->getValueOperand())) {
              if (pushLoad->isVolatile() || pushLoad->isAtomic() ||
                  registerNameOf(pushLoad->getPointerOperand()) == SPName) {
                accepted = false;
                break;
              }
            }
          }
        }
        llvm::SmallPtrSet<llvm::LoadInst *, 16> verified;
        if (accepted) {
          for (const auto &entry : fpEntries) {
            ValueDeltaMap shifted;
            for (const auto &deltaEntry : entry.second) {
              shifted[deltaEntry.first] = deltaEntry.second - d0;
            }
            ForwardLayoutOptions options;
            options.InitialDelta = -16;
            options.PadLow = -16;
            options.PadHigh = 0;
            options.IsFp80Pair = true;
            if (!validateForwardLayout(*entry.first, shifted, verified,
                                       options)) {
              accepted = false;
              break;
            }
          }
        }
        if (accepted &&
            (!slotHasOnlyVerifiedReaders(*high, verified) ||
             !slotHasOnlyVerifiedReaders(*low, verified))) {
          accepted = false;
        }
        if (!accepted) {
          return false;
        }
        PendingClobberedPushes.push_back(high);
        PendingClobberedPushes.push_back(low);
        Summary.ClobberedPadPushesFound += 2;
        for (llvm::StoreInst *taken : {high, low}) {
          if (auto *pushLoad = llvm::dyn_cast<llvm::LoadInst>(
                  taken->getValueOperand())) {
            bool onlyPushStores = true;
            for (llvm::User *user : pushLoad->users()) {
              if (user != high && user != low) {
                onlyPushStores = false;
                break;
              }
            }
            if (onlyPushStores) {
              Fp80ErasedPushLoads.insert(pushLoad);
            }
          }
        }
        if (TraceFunction == F.getName()) {
          llvm::errs() << "FP80_PAD fn=" << F.getName() << "\n";
        }
        return true;
      };
      auto operandEscapesWith = [&](llvm::Instruction &inst,
                                    const ValueDeltaMap &map) -> bool {
        for (unsigned index = 0; index < inst.getNumOperands(); ++index) {
          std::optional<int64_t> delta =
              deltaOf(map, inst.getOperand(index));
          if (!delta || *delta >= d0) {
            continue;
          }
          if (auto *binary =
                  llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
            if (binary->getOpcode() == llvm::Instruction::Add &&
                llvm::isa<llvm::ConstantInt>(
                    binary->getOperand(1 - index))) {
              continue;
            }
            if (binary->getOpcode() == llvm::Instruction::Sub &&
                index == 0 &&
                llvm::isa<llvm::ConstantInt>(binary->getOperand(1))) {
              continue;
            }
          }
          if (auto *intToPtr =
                  llvm::dyn_cast<llvm::IntToPtrInst>(&inst)) {
            if (intToPtrOnlyMemoryPointer(*intToPtr)) {
              continue;
            }
          }
          return true;
        }
        return false;
      };
      auto operandEscapes = [&](llvm::Instruction &inst) -> bool {
        return operandEscapesWith(inst, deltas);
      };
      for (llvm::Instruction &inst : block) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
          if (isStackPointerValue(load->getPointerOperand()) &&
              load->getType()->isIntegerTy(64)) {
            if (!currentDelta) {
              deltas.clear();
              currentDelta = 0;
            }
            deltas[load] = *currentDelta;
            continue;
          }
          if (state != Fp80State::None) {
            std::optional<int64_t> offset =
                pointerDelta(deltas, load->getPointerOperand());
            uint64_t loadBytes = storeSizeOf(load->getType());
            if ((offset &&
                 (loadBytes == 0 ||
                  overlapsRange(*offset, loadBytes, d0 - 16, d0))) ||
                operandEscapes(inst)) {
              resetState();
            }
          }
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          if (isStackPointerValue(store->getPointerOperand())) {
            if (store->isVolatile() || store->isAtomic()) {
              deltas.clear();
              currentDelta.reset();
              lastSPStep.reset();
              resetState();
              continue;
            }
            std::optional<int64_t> next =
                deltaOf(deltas, store->getValueOperand());
            if (!next) {
              deltas.clear();
              currentDelta.reset();
              lastSPStep.reset();
              resetState();
              continue;
            }
            std::optional<int64_t> step;
            if (currentDelta) {
              step = *next - *currentDelta;
            }
            if (state == Fp80State::ExpectLow &&
                (!step || *step != -8)) {
              resetState();
            } else if (state == Fp80State::ExpectFp) {
              resetState();
            }
            currentDelta = *next;
            lastSPStep = step;
            continue;
          }
          llvm::Type *valueType = store->getValueOperand()->getType();
          uint64_t valueSize = storeSizeOf(valueType);
          auto *intPtr =
              llvm::dyn_cast<llvm::IntToPtrInst>(store->getPointerOperand());
          std::optional<int64_t> ptrDelta;
          if (intPtr != nullptr) {
            ptrDelta = deltaOf(deltas, intPtr->getOperand(0));
          }
          bool isFpStoreShape =
              !store->isVolatile() && !store->isAtomic() && valueSize == 10 &&
              (valueType->isIntegerTy(80) || valueType->isX86_FP80Ty()) &&
              ptrDelta && *ptrDelta == d0 - 16;
          if (state == Fp80State::ExpectFp && isFpStoreShape) {
            std::vector<std::pair<llvm::StoreInst *, ValueDeltaMap>>
                fpEntries;
            fpEntries.emplace_back(store, deltas);
            (void)tryAcceptFp80(pendingHigh, pendingLow, fpEntries);
            resetState();
            continue;
          }
          bool isPushShape =
              !store->isVolatile() && !store->isAtomic() && valueSize == 8 &&
              intPtr != nullptr && intToPtrOnlyMemoryPointer(*intPtr) &&
              ptrDelta && currentDelta && *ptrDelta == *currentDelta &&
              lastSPStep && *lastSPStep == -8;
          if (isPushShape) {
            if (state == Fp80State::None) {
              pendingHigh = store;
              pendingLow = nullptr;
              d0 = *currentDelta + 8;
              state = Fp80State::ExpectLow;
            } else if (state == Fp80State::ExpectLow &&
                       *currentDelta == d0 - 16) {
              pendingLow = store;
              state = Fp80State::ExpectFp;
            } else {
              pendingHigh = store;
              pendingLow = nullptr;
              d0 = *currentDelta + 8;
              state = Fp80State::ExpectLow;
            }
            continue;
          }
          if (state != Fp80State::None) {
            if ((ptrDelta &&
                 (valueSize == 0 ||
                  overlapsRange(*ptrDelta, valueSize, d0 - 16, d0))) ||
                operandEscapes(inst)) {
              resetState();
            }
          }
          continue;
        }
        if (std::optional<int64_t> next =
                constantAddSubDelta(deltas, inst)) {
          deltas[&inst] = *next;
          continue;
        }
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call != nullptr) {
          if (!isLifterHelper(*call)) {
            resetState();
          }
          continue;
        }
        if (state != Fp80State::None && operandEscapes(inst)) {
          resetState();
        }
      }
      // 跨块 fp80：双 push 后块尾仍 ExpectFp 时，有界前向遍历全部后继
      // 路径；每条路径都必须以 d0-16 的 i80 store 终止（中途读槽、改
      // SP、非 helper 调用、无后继或回边均整体拒绝）。
      if (state == Fp80State::ExpectFp && pendingHigh != nullptr &&
          pendingLow != nullptr && currentDelta &&
          *currentDelta == d0 - 16) {
        constexpr size_t MaxForwardBlocks = 8;
        llvm::SmallPtrSet<llvm::BasicBlock *, 16> active;
        llvm::SmallPtrSet<llvm::BasicBlock *, 16> done;
        active.insert(&block);
        size_t visitedBlocks = 1;
        std::vector<std::pair<llvm::StoreInst *, ValueDeltaMap>> fpStores;
        llvm::SmallPtrSet<llvm::StoreInst *, 8> seenFpStores;
        std::function<bool(llvm::BasicBlock *, const ValueDeltaMap &)>
            visitSucc = [&](llvm::BasicBlock *succ,
                            const ValueDeltaMap &incomingDeltas) -> bool {
          if (succ == nullptr || active.count(succ) != 0) {
            return false;
          }
          if (done.count(succ) != 0 && succ->phis().empty()) {
            return true;
          }
          if (++visitedBlocks > MaxForwardBlocks) {
            return false;
          }
          active.insert(succ);
          ValueDeltaMap succDeltas = incomingDeltas;
          bool foundFpStore = false;
          bool failed = false;
          for (llvm::Instruction &inst : *succ) {
            if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
              if (isStackPointerValue(load->getPointerOperand()) &&
                  load->getType()->isIntegerTy(64)) {
                succDeltas[load] = d0 - 16;
                continue;
              }
              std::optional<int64_t> offset =
                  pointerDelta(succDeltas, load->getPointerOperand());
              uint64_t loadBytes = storeSizeOf(load->getType());
              if ((offset &&
                   (loadBytes == 0 ||
                    overlapsRange(*offset, loadBytes, d0 - 16, d0))) ||
                  operandEscapesWith(inst, succDeltas)) {
                failed = true;
                break;
              }
              continue;
            }
            if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
              if (isStackPointerValue(store->getPointerOperand())) {
                failed = true;
                break;
              }
              llvm::Type *valueType = store->getValueOperand()->getType();
              uint64_t valueSize = storeSizeOf(valueType);
              auto *intPtr = llvm::dyn_cast<llvm::IntToPtrInst>(
                  store->getPointerOperand());
              std::optional<int64_t> ptrDelta;
              if (intPtr != nullptr) {
                ptrDelta = deltaOf(succDeltas, intPtr->getOperand(0));
              }
              bool isFpStoreShape =
                  !store->isVolatile() && !store->isAtomic() &&
                  valueSize == 10 &&
                  (valueType->isIntegerTy(80) ||
                   valueType->isX86_FP80Ty()) &&
                  ptrDelta && *ptrDelta == d0 - 16;
              if (isFpStoreShape) {
                if (seenFpStores.insert(store).second) {
                  fpStores.emplace_back(store, succDeltas);
                }
                foundFpStore = true;
                break;
              }
              if ((ptrDelta &&
                   (valueSize == 0 ||
                    overlapsRange(*ptrDelta, valueSize, d0 - 16, d0))) ||
                  operandEscapesWith(inst, succDeltas)) {
                failed = true;
                break;
              }
              continue;
            }
            if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
              if (!isLifterHelper(*call)) {
                failed = true;
                break;
              }
              continue;
            }
            if (std::optional<int64_t> next =
                    constantAddSubDelta(succDeltas, inst)) {
              succDeltas[&inst] = *next;
              continue;
            }
            if (operandEscapesWith(inst, succDeltas)) {
              failed = true;
              break;
            }
          }
          if (failed) {
            active.erase(succ);
            return false;
          }
          if (foundFpStore) {
            active.erase(succ);
            done.insert(succ);
            return true;
          }
          llvm::SmallVector<llvm::BasicBlock *, 4> nextBlocks(
              llvm::successors(succ).begin(), llvm::successors(succ).end());
          if (nextBlocks.empty()) {
            active.erase(succ);
            return false;
          }
          for (llvm::BasicBlock *nextBlock : nextBlocks) {
            if (!visitSucc(nextBlock, succDeltas)) {
              active.erase(succ);
              return false;
            }
          }
          active.erase(succ);
          done.insert(succ);
          return true;
        };
        bool allPathsOk = true;
        llvm::SmallVector<llvm::BasicBlock *, 4> starts(
            llvm::successors(&block).begin(),
            llvm::successors(&block).end());
        for (llvm::BasicBlock *succ : starts) {
          if (!visitSucc(succ, deltas)) {
            allPathsOk = false;
            break;
          }
        }
        if (allPathsOk && !fpStores.empty()) {
          (void)tryAcceptFp80(pendingHigh, pendingLow, fpStores);
        }
      }
    }
  }

  struct BlockSpInfo {
    struct SlotStoreInfo {
      int64_t AddrMinusSp = 0;
      std::string ValueRegister;
    };
    llvm::DenseMap<llvm::StoreInst *, int64_t> SpStep;
    llvm::SmallPtrSet<llvm::StoreInst *, 16> UnknownSpStores;
    llvm::DenseMap<llvm::StoreInst *, SlotStoreInfo> SlotStores;
  };

  // 前置 outgoing 区校验：从标准外部调用 C 反向有界遍历，证明每条到达
  // 路径在 C 之前至少分配了 totalReclaim 字节；同时收集同寄存器非补位
  // push 命中的偏移（badOffsets）。遇环走 visited 跳过、入口不足、
  // 非 helper 调用、正步长或未跟踪 @RSP 写即整体拒绝。
  bool verifyOutgoingAllocation(
      llvm::CallBase &call, int64_t totalReclaim,
      const std::vector<CandPop> &pops, std::set<int64_t> &badOffsets) {
    std::map<llvm::BasicBlock *, BlockSpInfo> cache;
    auto getInfo = [&](llvm::BasicBlock *block) -> BlockSpInfo & {
      auto found = cache.find(block);
      if (found != cache.end()) {
        return found->second;
      }
      BlockSpInfo info;
      ValueDeltaMap deltas;
      std::optional<int64_t> current;
      for (llvm::Instruction &inst : *block) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
          if (isStackPointerValue(load->getPointerOperand()) &&
              load->getType()->isIntegerTy(64)) {
            if (!current) {
              deltas.clear();
              current = 0;
            }
            deltas[load] = *current;
          }
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          if (isStackPointerValue(store->getPointerOperand())) {
            if (store->isVolatile() || store->isAtomic()) {
              info.UnknownSpStores.insert(store);
              deltas.clear();
              current.reset();
              continue;
            }
            std::optional<int64_t> next =
                deltaOf(deltas, store->getValueOperand());
            if (!next || !current) {
              info.UnknownSpStores.insert(store);
              deltas.clear();
              current.reset();
              continue;
            }
            info.SpStep[store] = *next - *current;
            current = *next;
            continue;
          }
          std::optional<int64_t> ptrDelta =
              pointerDelta(deltas, store->getPointerOperand());
          if (ptrDelta && current) {
            BlockSpInfo::SlotStoreInfo slotInfo;
            slotInfo.AddrMinusSp = *ptrDelta - *current;
            if (auto *valueLoad = llvm::dyn_cast<llvm::LoadInst>(
                    store->getValueOperand())) {
              if (isRegisterGlobal(valueLoad->getPointerOperand())) {
                slotInfo.ValueRegister =
                    registerNameOf(valueLoad->getPointerOperand());
              }
            }
            info.SlotStores[store] = slotInfo;
          }
          continue;
        }
        if (std::optional<int64_t> next =
                constantAddSubDelta(deltas, inst)) {
          deltas[&inst] = *next;
        }
      }
      return cache.emplace(block, std::move(info)).first->second;
    };
    auto popRegisterAt = [&](int64_t offset) -> std::string {
      for (const CandPop &pop : pops) {
        if (pop.Offset == offset) {
          return pop.Register;
        }
      }
      return std::string();
    };
    struct PreItem {
      llvm::BasicBlock *Block = nullptr;
      llvm::Instruction *Stop = nullptr;
      int64_t Alloc = 0;
      bool FullBlock = false;
    };
    std::vector<PreItem> work;
    std::set<std::pair<llvm::BasicBlock *, int64_t>> visited;
    work.push_back(
        {call.getParent(), call.getPrevNode(), 0, false});
    constexpr size_t MaxPreBlocks = 32;
    constexpr size_t MaxPreInsts = 1024;
    size_t scanned = 0;
    while (!work.empty()) {
      PreItem item = work.back();
      work.pop_back();
      if (item.Block == nullptr || item.Alloc >= totalReclaim) {
        continue;
      }
      if (item.FullBlock) {
        auto key = std::make_pair(item.Block, item.Alloc);
        if (!visited.insert(key).second) {
          continue;
        }
        if (visited.size() > MaxPreBlocks) {
          return false;
        }
      }
      BlockSpInfo &info = getInfo(item.Block);
      llvm::Instruction *inst =
          item.FullBlock ? item.Block->getTerminator() : item.Stop;
      for (; inst != nullptr; inst = inst->getPrevNode()) {
        if (++scanned > MaxPreInsts) {
          return false;
        }
        if (item.Alloc >= totalReclaim) {
          break;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
          if (isStackPointerValue(store->getPointerOperand())) {
            if (info.UnknownSpStores.count(store) != 0) {
              return false;
            }
            auto stepFound = info.SpStep.find(store);
            if (stepFound == info.SpStep.end()) {
              return false;
            }
            if (stepFound->second > 0) {
              return false;
            }
            item.Alloc -= stepFound->second;
            continue;
          }
          auto slotFound = info.SlotStores.find(store);
          if (slotFound != info.SlotStores.end()) {
            int64_t offset = item.Alloc + slotFound->second.AddrMinusSp;
            if (offset >= 0 && offset < totalReclaim) {
              std::string wanted = popRegisterAt(offset);
              if (!wanted.empty() &&
                  slotFound->second.ValueRegister == wanted) {
                badOffsets.insert(offset);
              }
            }
          }
          continue;
        }
        if (auto *otherCall = llvm::dyn_cast<llvm::CallBase>(inst)) {
          if (!isLifterHelper(*otherCall)) {
            return false;
          }
          continue;
        }
      }
      if (item.Alloc >= totalReclaim) {
        continue;
      }
      if (llvm::pred_empty(item.Block)) {
        return false;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(item.Block)) {
        work.push_back(
            {predecessor, predecessor->getTerminator(), item.Alloc, true});
      }
    }
    return true;
  }

  // 对标准外部调用 C 前向收集紧邻的 outgoing 回收 pop 序列，再做前置
  // outgoing 区校验与逐 pop 过滤，合格者加入候选。
  void collectClobberedPopsForCall(llvm::CallBase &call,
                                   std::vector<CandPop> &out,
                                   llvm::SmallPtrSetImpl<llvm::LoadInst *>
                                       &rejectedLoads) {
    ValueDeltaMap deltas;
    PtrDeltaMap ptrDeltas;
    auto trackPointerDelta = [&](const llvm::Instruction &inst) {
      if (auto *integer = llvm::dyn_cast<llvm::IntToPtrInst>(&inst)) {
        if (auto base = deltaOf(deltas, integer->getOperand(0))) {
          ptrDeltas[integer] = *base;
        }
        return;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst)) {
        auto found = ptrDeltas.find(gep->getPointerOperand());
        if (found == ptrDeltas.end()) {
          return;
        }
        llvm::APInt byteOffset(
            Layout.getIndexSizeInBits(gep->getPointerAddressSpace()), 0);
        if (!gep->accumulateConstantOffset(Layout, byteOffset) ||
            byteOffset.getBitWidth() > 64) {
          return;
        }
        __int128 sum = static_cast<__int128>(found->second) +
                       static_cast<__int128>(byteOffset.getSExtValue());
        if (sum >= static_cast<__int128>(
                       std::numeric_limits<int64_t>::min()) &&
            sum <=
                static_cast<__int128>(std::numeric_limits<int64_t>::max())) {
          ptrDeltas[gep] = static_cast<int64_t>(sum);
        }
        return;
      }
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(&inst)) {
        auto found = ptrDeltas.find(cast->getOperand(0));
        if (found != ptrDeltas.end()) {
          ptrDeltas[cast] = found->second;
        }
        return;
      }
      if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(&inst)) {
        auto found = ptrDeltas.find(cast->getOperand(0));
        if (found != ptrDeltas.end()) {
          ptrDeltas[cast] = found->second;
        }
      }
    };
    int64_t currentDelta = 0;
    llvm::Instruction *inst = call.getNextNode();
    unsigned branchHops = 0;
    unsigned crossedZeroArgCalls = 0;
    size_t scanned = 0;
    std::vector<CandPop> pops;
    std::optional<CandPop> pending;
    std::vector<std::pair<int64_t, uint64_t>> readRanges;
    bool success = false;
    llvm::StoreInst *reclaimEndInst = nullptr;
    while (!success) {
      if (inst == nullptr) {
        return;
      }
      bool followedBranch = false;
      for (; inst != nullptr; inst = inst->getNextNode()) {
        if (++scanned > 512) {
          return;
        }
        if (!trackedSpanOperandsContained(*inst, deltas)) {
          return;
        }
        trackPointerDelta(*inst);
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
          if (isStackPointerValue(load->getPointerOperand())) {
            if (load->getType()->isIntegerTy(64)) {
              deltas[load] = currentDelta;
            }
            continue;
          }
          std::optional<int64_t> offset =
              pointerDelta(deltas, load->getPointerOperand());
          if (offset && *offset == currentDelta) {
            if (pending || load->isVolatile() || load->isAtomic() ||
                !load->getType()->isIntegerTy(64) || !load->hasOneUse()) {
              return;
            }
            auto *regStore =
                llvm::dyn_cast<llvm::StoreInst>(*load->user_begin());
            if (regStore == nullptr ||
                regStore->getValueOperand() != load ||
                regStore->getParent() != load->getParent() ||
                !isRegisterGlobal(regStore->getPointerOperand())) {
              return;
            }
            bool storeFollows = false;
            for (llvm::Instruction *next = load->getNextNode();
                 next != nullptr; next = next->getNextNode()) {
              if (next == regStore) {
                storeFollows = true;
                break;
              }
              if (next->isTerminator()) {
                break;
              }
            }
            if (!storeFollows) {
              return;
            }
            std::string reg =
                registerNameOf(regStore->getPointerOperand());
            if (reg.empty() || reg == SPName) {
              return;
            }
            CandPop cand;
            cand.Load = load;
            cand.RegStore = regStore;
            cand.Register = reg;
            cand.Offset = *offset;
            pending = cand;
            continue;
          }
          if (offset) {
            if (*offset < currentDelta) {
              return;
            }
            uint64_t loadBytes = storeSizeOf(load->getType());
            if (loadBytes == 0) {
              return;
            }
            // 记录尚未回收的 outgoing 区非 pop 栈读范围，得到最终
            // currentDelta 后拒绝任何落在 [0, currentDelta) 内的读取。
            readRanges.emplace_back(*offset, loadBytes);
          }
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
          if (!isStackPointerValue(store->getPointerOperand()) &&
              deltaOf(deltas, store->getValueOperand()).has_value()) {
            return;
          }
          if (isStackPointerValue(store->getPointerOperand())) {
            if (store->isVolatile() || store->isAtomic()) {
              return;
            }
            std::optional<int64_t> next =
                deltaOf(deltas, store->getValueOperand());
            if (!next) {
              return;
            }
            int64_t step = *next - currentDelta;
            if (step == 8) {
              currentDelta = *next;
              if (pending) {
                pops.push_back(*pending);
                pending.reset();
              }
              if (currentDelta >= 16 && currentDelta % 16 == 0) {
                success = true;
                reclaimEndInst = store;
                break;
              }
              continue;
            }
            if (step > 0 && step % 8 == 0 && !pending) {
              currentDelta = *next;
              if (currentDelta >= 16 && currentDelta % 16 == 0) {
                success = true;
                reclaimEndInst = store;
                break;
              }
              continue;
            }
            return;
          }
          if (pointerDelta(deltas, store->getPointerOperand())) {
            return;
          }
          continue;
        }
        if (std::optional<int64_t> next =
                constantAddSubDelta(deltas, *inst)) {
          deltas[inst] = *next;
          continue;
        }
        if (auto *otherCall = llvm::dyn_cast<llvm::CallBase>(inst)) {
          for (const llvm::Value *argument : otherCall->args()) {
            if (deltaOf(deltas, argument).has_value()) {
              return;
            }
          }
          if (!isLifterHelper(*otherCall)) {
            if (!pending && currentDelta == 0 &&
                crossedZeroArgCalls < 3 && !otherCall->isTailCall() &&
                isZeroStackArgCall(*otherCall)) {
              ++crossedZeroArgCalls;
              continue;
            }
            return;
          }
          continue;
        }
        if (inst->isTerminator()) {
          auto *branch = llvm::dyn_cast<llvm::BranchInst>(inst);
          if (branch == nullptr || branch->isConditional() || pending ||
              ++branchHops > 2) {
            return;
          }
          llvm::BasicBlock *successor = branch->getSuccessor(0);
          if (successor == nullptr) {
            return;
          }
          inst = &successor->front();
          followedBranch = true;
          break;
        }
      }
      if (!followedBranch && !success) {
        return;
      }
    }
    if (success && reclaimEndInst != nullptr) {
      ValueDeltaMap initialDeltas;
      PtrDeltaMap initialPtrDeltas;
      for (const auto &entry : deltas) {
        initialDeltas[entry.first] = entry.second - currentDelta;
      }
      for (const auto &entry : ptrDeltas) {
        initialPtrDeltas[entry.first] = entry.second - currentDelta;
      }
      if (hasPostReclaimOutgoingSlotRead(
              reclaimEndInst, currentDelta,
              !Addresses.stackPointerBefore(call).has_value(),
              &initialDeltas, &initialPtrDeltas)) {
        return;
      }
    }
    for (const auto &range : readRanges) {
      if (overlapsRange(range.first, range.second, 0, currentDelta)) {
        return;
      }
    }
    if (pops.empty()) {
      return;
    }
    std::set<int64_t> badOffsets;
    if (!verifyOutgoingAllocation(call, currentDelta, pops, badOffsets)) {
      return;
    }
    for (const CandPop &pop : pops) {
      if (badOffsets.count(pop.Offset) != 0) {
        rejectedLoads.insert(pop.Load);
        continue;
      }
      std::optional<NativeStackAddress> address =
          Addresses.addressForPointer(pop.Load->getPointerOperand());
      if (address && PrologueSaveSlots.count(slotKey(*address)) != 0) {
        rejectedLoads.insert(pop.Load);
        continue;
      }
      if (!isClobberEligibleRegister(pop.Register) &&
          CalleeSaved.count(pop.Register) == 0) {
        continue;
      }
      bool duplicate = false;
      for (const CandPop &existing : out) {
        if (existing.Load == pop.Load) {
          duplicate = true;
          break;
        }
      }
      if (!duplicate) {
        out.push_back(pop);
      }
    }
  }

  void identifyClobberedCallsitePads() {
    std::vector<CandPop> candPops;
    llvm::SmallPtrSet<llvm::LoadInst *, 32> rejectedPopLoads;
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      bool exactInternalCalleeWithPad = false;
      const llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && !callee->isDeclaration() &&
          !call->isTailCall()) {
        auto found = CalleeInfo.find(callee);
        if (found != CalleeInfo.end() && found->second.ExactUpperBound &&
            found->second.Bytes % 16 == 8) {
          exactInternalCalleeWithPad = true;
        }
      }
      if (isStandardExternalClobber(*call) ||
          (!isLifterHelper(*call) &&
           hintedCallsiteStackBytes(*call, Options).has_value()) ||
          exactInternalCalleeWithPad) {
        collectClobberedPopsForCall(*call, candPops, rejectedPopLoads);
      }
    }
    llvm::SmallPtrSet<llvm::LoadInst *, 32> candPopLoads;
    for (const CandPop &pop : candPops) {
      candPopLoads.insert(pop.Load);
    }
    std::vector<CandPush> candPushes;
    for (llvm::BasicBlock &block : F) {
      ValueDeltaMap deltas;
      std::optional<int64_t> currentDelta;
      llvm::StoreInst *lastSPStore = nullptr;
      std::optional<int64_t> lastSPStep;
      bool lastSPStoreCanPad = false;
      for (llvm::Instruction &inst : block) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
          if (isStackPointerValue(load->getPointerOperand()) &&
              load->getType()->isIntegerTy(64)) {
            if (!currentDelta) {
              deltas.clear();
              currentDelta = 0;
            }
            deltas[load] = *currentDelta;
          }
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          if (isStackPointerValue(store->getPointerOperand())) {
            if (store->isVolatile() || store->isAtomic()) {
              deltas.clear();
              currentDelta.reset();
              lastSPStore = nullptr;
              lastSPStep.reset();
              lastSPStoreCanPad = false;
              continue;
            }
            std::optional<int64_t> next =
                deltaOf(deltas, store->getValueOperand());
            if (!next) {
              deltas.clear();
              currentDelta.reset();
              lastSPStore = nullptr;
              lastSPStep.reset();
              lastSPStoreCanPad = false;
              continue;
            }
            std::optional<int64_t> step;
            if (currentDelta) {
              step = *next - *currentDelta;
            }
            currentDelta = *next;
            lastSPStore = store;
            lastSPStep = step;
            lastSPStoreCanPad = true;
            continue;
          }
          if (currentDelta) {
            collectClobberedPushCandidate(*store, deltas, *currentDelta,
                                          lastSPStore, lastSPStep,
                                          lastSPStoreCanPad, candPopLoads,
                                          &rejectedPopLoads, candPushes);
          }
          continue;
        }
        if (std::optional<int64_t> next =
                constantAddSubDelta(deltas, inst)) {
          deltas[&inst] = *next;
          continue;
        }
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call != nullptr && !isLifterHelper(*call)) {
          lastSPStoreCanPad = false;
        }
      }
    }
    // 共归纳收缩不动点（最多 16 轮，单调收缩直至收敛）。
    std::vector<CandPop> activePops = candPops;
    std::vector<CandPush> activePushes = candPushes;
    bool converged = false;
    for (unsigned round = 0; round < 16; ++round) {
      bool changed = false;
      llvm::SmallPtrSet<const llvm::LoadInst *, 32> ignoredReads;
      for (const CandPush &push : activePushes) {
        ignoredReads.insert(push.Load);
      }
      for (llvm::LoadInst *load : Fp80ErasedPushLoads) {
        ignoredReads.insert(load);
      }
      std::vector<CandPop> nextPops;
      for (const CandPop &pop : activePops) {
        const bool requireLocalOverwriteOnly =
            CalleeSaved.count(pop.Register) != 0;
        if (isRegisterDeadAfter(*pop.RegStore, pop.Register,
                                &ignoredReads, requireLocalOverwriteOnly)) {
          nextPops.push_back(pop);
        } else {
          changed = true;
        }
      }
      activePops = nextPops;
      llvm::SmallPtrSet<llvm::StoreInst *, 32> ignoredWrites;
      llvm::SmallPtrSet<llvm::LoadInst *, 32> activePopLoads;
      for (const CandPop &pop : activePops) {
        ignoredWrites.insert(pop.RegStore);
        activePopLoads.insert(pop.Load);
      }
      std::vector<CandPush> nextPushes;
      for (CandPush &push : activePushes) {
        // RequireKnownCalleeD 含“调用点提示钉死 D”的变参调用点：此时
        // 前向布局校验已逐调用点验证 D 与布局精确相等，无需再要求
        // 全路径纯外部 clobber；复验仍会拒绝 D 不匹配或槽被非回收
        // load 观测的候选。
        bool pushOk = push.RequireKnownCalleeD ||
                      hasPureExternalClobber(*push.Load, push.Register,
                                             &ignoredWrites);
        if (!pushOk ||
            !validateClobberedPushCandidate(push, activePopLoads,
                                            &ignoredReads,
                                            &rejectedPopLoads)) {
          changed = true;
          continue;
        }
        nextPushes.push_back(push);
      }
      activePushes = nextPushes;
      if (!changed) {
        converged = true;
        break;
      }
    }
    if (!converged) {
      // 未收敛的候选集不能成对提升：保守整体放弃本函数这批候选。
      activePops.clear();
      activePushes.clear();
    }
    for (CandPush &push : activePushes) {
      if (isPendingClobberedStore(push.Store)) {
        continue;
      }
      PendingClobberedPushes.push_back(push.Store);
      ++Summary.ClobberedPadPushesFound;
      if (TraceFunction == F.getName()) {
        llvm::errs() << "CLOBBER_PAD fn=" << F.getName()
                     << " reg=" << push.Register
                     << " bb=" << push.Store->getParent()->getName()
                     << "\n";
      }
    }
    for (const CandPop &pop : activePops) {
      bool duplicate = false;
      for (const CandPop &existing : PendingClobberedReclaims) {
        if (existing.Load == pop.Load) {
          duplicate = true;
          break;
        }
      }
      if (!duplicate) {
        PendingClobberedReclaims.push_back(pop);
      }
    }
  }

  // outgoing 区里的指针值一旦作为实参传给 callee，callee 就可能读到补位槽；
  // 这时不能把补位 store 当死值删掉。
  bool outgoingRegionEscapes(llvm::CallBase &call,
                             const NativeStackAddress &low,
                             const NativeStackAddress &high) {
    for (llvm::Use &argument : call.args()) {
      if (valueInRegion(argument.get(), low, high)) {
        return true;
      }
    }
    int64_t span = high.Offset - low.Offset;
    for (int64_t offset = 0; offset < span; offset += 8) {
      std::optional<NativeStackAddress> slot =
          nativeStackAddressWithOffset(low, offset);
      if (!slot) {
        continue;
      }
      SlotDefs defs = defsAt(&call, slotKey(*slot));
      for (llvm::StoreInst *store : defs.Stores) {
        if (valueInRegion(store->getValueOperand(), low, high)) {
          return true;
        }
      }
    }
    return false;
  }

  bool valueInRegion(llvm::Value *value, const NativeStackAddress &low,
                     const NativeStackAddress &high) {
    if (value == nullptr) {
      return false;
    }
    if (value->getType()->isPointerTy()) {
      std::optional<NativeStackAddress> address =
          Addresses.addressForPointer(value);
      if (address && addressInRange(*address, low, high)) {
        return true;
      }
    }
    std::optional<NativeStackAddress> address =
        Addresses.addressForIntegerValue(value);
    return address && addressInRange(*address, low, high);
  }

  // -------------------------------------------------------------------------
  // 回收 pop
  // -------------------------------------------------------------------------

  void collectReclaimCandidates() {
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr || load->isVolatile() || load->isAtomic()) {
        continue;
      }
      std::optional<SlotAccess> access =
          slotAccessAtStackTop(*load, load->getPointerOperand(), Addresses);
      if (!access) {
        continue;
      }
      if (!load->hasOneUse()) {
        if (!isRegisterGlobalUser(load)) {
          continue;
        }
        ++Summary.SkippedMultiUse;
        continue;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(*load->user_begin());
      if (store == nullptr || !isRegisterGlobal(store->getPointerOperand())) {
        continue;
      }
      ++Summary.ReclaimLoadsFound;
      PopRecord record;
      record.Load = load;
      record.RegisterStore = store;
      record.Key = access->Key;
      record.Register = registerNameOf(store->getPointerOperand());
      record.Offset = access->Address.Offset;
      PendingReclaims.push_back(record);
    }
    // PendingReclaims 后续不再增删元素（只改字段），这里建 load -> 记录的
    // 索引给 isDeadPadReclaim 复用 PopRecord 的 Rewrite 结论。
    for (PopRecord &record : PendingReclaims) {
      PopRecordByLoad[record.Load] = &record;
    }
  }

  bool hasSameRegisterPushAt(const SlotKey &key,
                             const std::string &registerName) {
    auto found = PushesBySlot.find(key);
    if (found == PushesBySlot.end()) {
      return false;
    }
    for (llvm::StoreInst *store : found->second) {
      auto record = PushRecordByStore.find(store);
      if (record == PushRecordByStore.end() ||
          record->second.Register.empty()) {
        continue;
      }
      if (PadPushSet.count(store) != 0) {
        continue;
      }
      if (record->second.Register == registerName) {
        return true;
      }
    }
    return false;
  }

  // 真实 pop 与 `mov (%rsp), %reg` 的区分：load 到寄存器写回之间必须有一次
  // `@RSP += 8`。同一块里的第一条 pop 前面没有上一条 @RSP 写，
  // spDeltaOfStore 只能返回 nullopt，所以再比较写回的 SP 与 load 使用的 SP。
  bool hasPopStackAdjustment(const PopRecord &record) {
    llvm::BasicBlock *block = record.Load->getParent();
    if (block == nullptr || record.RegisterStore->getParent() != block) {
      return false;
    }
    auto stackPointerStore =
        [&](llvm::Instruction &inst) -> llvm::StoreInst * {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr || !isRegisterGlobal(store->getPointerOperand()) ||
          registerNameOf(store->getPointerOperand()) != SPName) {
        return nullptr;
      }
      return store;
    };
    auto advancesByEight = [&](llvm::StoreInst *store) {
      std::optional<int64_t> delta = spDeltaOfStore(store);
      if (delta && *delta == 8) {
        return true;
      }
      std::optional<NativeStackAddress> before =
          Addresses.stackPointerBefore(*record.Load);
      std::optional<NativeStackAddress> after =
          Addresses.addressForIntegerValue(store->getValueOperand());
      if (!before || !after || before->Kind != after->Kind ||
          before->Base != after->Base) {
        return false;
      }
      const __int128 diff =
          static_cast<__int128>(after->Offset) -
          static_cast<__int128>(before->Offset);
      return diff == 8;
    };
    bool started = false;
    bool passedRegisterStore = false;
    for (llvm::Instruction &inst : *block) {
      if (&inst == record.Load) {
        started = true;
        continue;
      }
      if (!started) {
        continue;
      }
      if (&inst == record.RegisterStore) {
        passedRegisterStore = true;
        continue;
      }
      if (llvm::StoreInst *store = stackPointerStore(inst)) {
        if (advancesByEight(store)) {
          return true;
        }
        if (passedRegisterStore) {
          break;
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (isLifterHelper(*call)) {
          continue;
        }
        // load 与写回之间出现真实调用，pop 序列已被打断。
        if (!passedRegisterStore) {
          return false;
        }
        break;
      }
      // 寄存器写回之后只允许紧邻的 SP 更新；其它指令说明 pop 序列结束。
      if (passedRegisterStore) {
        break;
      }
    }
    return false;
  }

  // 序言补位寄存器在补位 push 之前是否被局部写过。用于 RAX 返回值的保守
  // 保护：`mov %rbx,%rcx; push %rcx; ...; pop %rax; ret` 不能当成补位删掉。
  bool hasLocalWriteBeforeProloguePad(llvm::StringRef registerName) {
    if (ProloguePadPush == nullptr || registerName.empty()) {
      return true;
    }
    for (llvm::Instruction &inst : F.getEntryBlock()) {
      if (&inst == ProloguePadPush) {
        break;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (isRegisterGlobal(store->getPointerOperand()) &&
            registerNameOf(store->getPointerOperand()) == registerName) {
          return true;
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee == nullptr || call->arg_empty() ||
          !callee->getName().starts_with("notdec.partial_write.")) {
        continue;
      }
      if (isRegisterGlobal(call->getArgOperand(0)) &&
          registerNameOf(call->getArgOperand(0)) == registerName) {
        return true;
      }
    }
    return false;
  }

  bool valueResolvesToExactPad(llvm::Value *value,
                               const NativeStackAddress &pad) {
    if (value == nullptr) {
      return false;
    }
    std::optional<NativeStackAddress> address;
    if (value->getType()->isPointerTy()) {
      address = Addresses.addressForPointer(value);
    }
    if (!address) {
      address = Addresses.addressForIntegerValue(value);
    }
    return address && *address == pad;
  }

  static uint8_t padByteMask(const NativeStackAddress &address, uint64_t size,
                             int64_t padOff) {
    if (size == 0) {
      // 类型无定长大小（unsized/scalable）：无法确定覆盖字节范围，保守按
      // 整个 8 字节补位槽都可能被触碰处理。
      (void)address;
      (void)padOff;
      return 0xff;
    }
    __int128 low = static_cast<__int128>(address.Offset);
    __int128 high = low + static_cast<__int128>(size);
    __int128 padLow = static_cast<__int128>(padOff);
    __int128 padHigh = padLow + 8;
    if (low >= padHigh || high <= padLow) {
      return 0;
    }
    __int128 from = low > padLow ? low : padLow;
    __int128 to = high < padHigh ? high : padHigh;
    uint8_t mask = 0;
    for (__int128 byte = from; byte < to; ++byte) {
      int bit = static_cast<int>(byte - padLow);
      if (bit >= 0 && bit < 8) {
        mask |= static_cast<uint8_t>(1u << bit);
      }
    }
    return mask;
  }

  // 逆向检查调用点的 register 参数（pre-register-SSA 的提升 IR 用
  // `store i64 %sp, ptr @RCX; call @callee()` 传参）。只有所有到达路径
  // 上最近一次写该寄存器都是写入 pad 起始地址的 8 字节 store 才返回 true；
  // 遇到真实 call（caller-saved 参数寄存器被破坏）、partial_write、环或
  // 到达入口仍未写时保守返回 false。
  bool registerHoldsPadPointerAtCall(const llvm::CallBase &call,
                                     llvm::StringRef reg,
                                     const NativeStackAddress &pad) {
    struct WorkItem {
      llvm::BasicBlock *Block = nullptr;
      llvm::Instruction *Stop = nullptr;
    };
    std::vector<WorkItem> work;
    work.push_back(
        {const_cast<llvm::BasicBlock *>(call.getParent()),
         static_cast<llvm::Instruction *>(
             const_cast<llvm::CallBase *>(&call))});
    std::set<std::pair<llvm::BasicBlock *, llvm::Instruction *>> visited;
    constexpr size_t MaxBlocks = 64;
    constexpr size_t MaxInstructions = 16384;
    size_t blocksVisited = 0;
    size_t scanned = 0;
    while (!work.empty()) {
      WorkItem item = work.back();
      work.pop_back();
      if (item.Block == nullptr) {
        return false;
      }
      if (!visited.insert({item.Block, item.Stop}).second) {
        continue;
      }
      if (++blocksVisited > MaxBlocks) {
        return false;
      }
      bool satisfied = false;
      llvm::Instruction *inst =
          item.Stop ? item.Stop->getPrevNode() : item.Block->getTerminator();
      for (; inst != nullptr; inst = inst->getPrevNode()) {
        if (++scanned > MaxInstructions) {
          return false;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
          if (isRegisterGlobal(store->getPointerOperand()) &&
              registerNameOf(store->getPointerOperand()) == reg) {
            if (storeSizeOf(store->getValueOperand()->getType()) == 8 &&
                valueResolvesToExactPad(store->getValueOperand(), pad)) {
              satisfied = true;
              break;
            }
            return false;
          }
          continue;
        }
        if (auto *callInst = llvm::dyn_cast<llvm::CallBase>(inst)) {
          if (isLifterHelper(*callInst)) {
            if (isPartialWriteToRegister(*callInst, reg)) {
              return false;
            }
            continue;
          }
          return false;
        }
        if (auto *rmw = llvm::dyn_cast<llvm::AtomicRMWInst>(inst)) {
          if (isRegisterGlobal(rmw->getPointerOperand()) &&
              registerNameOf(rmw->getPointerOperand()) == reg) {
            return false;
          }
          continue;
        }
        if (auto *cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(inst)) {
          if (isRegisterGlobal(cmpxchg->getPointerOperand()) &&
              registerNameOf(cmpxchg->getPointerOperand()) == reg) {
            return false;
          }
          continue;
        }
      }
      if (satisfied) {
        continue;
      }
      if (llvm::pred_empty(item.Block)) {
        return false;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(item.Block)) {
        work.push_back({predecessor, nullptr});
      }
    }
    return true;
  }

  bool callPassesPadPointer(const llvm::CallBase &call,
                            const NativeStackAddress &pad,
                            const bool (&argRegHasPadStore)[6]) {
    for (const llvm::Use &argument : call.args()) {
      if (valueResolvesToExactPad(const_cast<llvm::Value *>(argument.get()),
                                  pad)) {
        return true;
      }
    }
    static const llvm::StringRef argRegs[] = {"RDI", "RSI", "RDX",
                                              "RCX", "R8",  "R9"};
    for (int index = 0; index < 6; ++index) {
      if (!argRegHasPadStore[index]) {
        continue;
      }
      if (registerHoldsPadPointerAtCall(call, argRegs[index], pad)) {
        return true;
      }
    }
    return false;
  }

  // 条件 5：pad 槽的每个直接 load 所读字节，在所有到达路径上都必须先被
  // 局部 store 或把 &slot 作为参数传出的 call 初始化。用 8 字节 must-init
  // 位图做前向定点：入口为 0，merge 取交集（AND），真正可能读到入口 RAX
  // 的路径会被拒绝。局部窄写只覆盖实际写入的字节，避免高半部仍读到入口值。
  bool padSlotLoadsAlwaysInitialized(const NativeStackAddress &pad,
                                     const SlotKey &padKey) {
    (void)padKey;
    if (F.empty()) {
      return true;
    }
    bool argRegHasPadStore[6] = {false, false, false,
                                 false, false, false};
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr ||
          storeSizeOf(store->getValueOperand()->getType()) != 8 ||
          !isRegisterGlobal(store->getPointerOperand())) {
        continue;
      }
      int index = gpArgIndex(registerNameOf(store->getPointerOperand()));
      if (index < 0) {
        continue;
      }
      if (valueResolvesToExactPad(store->getValueOperand(), pad)) {
        argRegHasPadStore[index] = true;
      }
    }
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> reachable;
    std::vector<llvm::BasicBlock *> order;
    std::vector<llvm::BasicBlock *> work{&F.getEntryBlock()};
    while (!work.empty()) {
      llvm::BasicBlock *block = work.back();
      work.pop_back();
      if (block == nullptr || !reachable.insert(block).second) {
        continue;
      }
      order.push_back(block);
      for (llvm::BasicBlock *successor : llvm::successors(block)) {
        work.push_back(successor);
      }
    }
    auto sameBase = [&](const NativeStackAddress &address) {
      return address.Kind == pad.Kind && address.Base == pad.Base;
    };
    std::map<llvm::BasicBlock *, uint8_t> gen;
    std::map<llvm::BasicBlock *, uint8_t> required;
    for (llvm::BasicBlock *block : order) {
      uint8_t current = 0;
      uint8_t need = 0;
      for (llvm::Instruction &inst : *block) {
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          if (store == ProloguePadPush) {
            continue;
          }
          auto address =
              Addresses.addressForPointer(store->getPointerOperand());
          if (address && sameBase(*address)) {
            current |= padByteMask(
                *address,
                storeSizeOf(store->getValueOperand()->getType()),
                pad.Offset);
          }
          continue;
        }
        if (auto *rmw = llvm::dyn_cast<llvm::AtomicRMWInst>(&inst)) {
          auto address = Addresses.addressForPointer(rmw->getPointerOperand());
          if (address && sameBase(*address)) {
            uint8_t mask = padByteMask(
                *address, storeSizeOf(rmw->getValOperand()->getType()),
                pad.Offset);
            need |= static_cast<uint8_t>(mask &
                                         static_cast<uint8_t>(~current));
            current |= mask;
          }
          continue;
        }
        if (auto *cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&inst)) {
          auto address =
              Addresses.addressForPointer(cmpxchg->getPointerOperand());
          if (address && sameBase(*address)) {
            uint8_t mask = padByteMask(
                *address,
                storeSizeOf(cmpxchg->getCompareOperand()->getType()),
                pad.Offset);
            need |= static_cast<uint8_t>(mask &
                                         static_cast<uint8_t>(~current));
            current |= mask;
          }
          continue;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
          auto address =
              Addresses.addressForPointer(load->getPointerOperand());
          if (address && sameBase(*address)) {
            uint8_t mask =
                padByteMask(*address, storeSizeOf(load->getType()), pad.Offset);
            need |= static_cast<uint8_t>(mask &
                                         static_cast<uint8_t>(~current));
          }
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
          if (!isLifterHelper(*call) &&
              callPassesPadPointer(*call, pad, argRegHasPadStore)) {
            current = 0xFF;
          }
          continue;
        }
      }
      gen[block] = current;
      required[block] = need;
    }
    std::map<llvm::BasicBlock *, uint8_t> in;
    for (llvm::BasicBlock *block : order) {
      in[block] = block == &F.getEntryBlock() ? 0 : 0xFF;
    }
    const size_t maxIterations = order.size() * 9 + 8;
    for (size_t iteration = 0; iteration <= maxIterations; ++iteration) {
      bool changed = false;
      for (llvm::BasicBlock *block : order) {
        if (block == &F.getEntryBlock()) {
          continue;
        }
        uint8_t merged = 0xFF;
        bool sawPredecessor = false;
        for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
          if (reachable.count(predecessor) == 0) {
            continue;
          }
          sawPredecessor = true;
          merged &= static_cast<uint8_t>(in[predecessor] | gen[predecessor]);
        }
        if (!sawPredecessor) {
          merged = 0;
        }
        if (in[block] != merged) {
          in[block] = merged;
          changed = true;
        }
      }
      if (!changed) {
        for (llvm::BasicBlock *block : order) {
          if ((required[block] &
               static_cast<uint8_t>(~in[block])) != 0) {
            return false;
          }
        }
        return true;
      }
    }
    return false;
  }

  // 序言 `push %rax` 的冗余入口 store：仅 x86-64 SysV（入口统一检查）非
  // 变参函数中，紧接 callee-saved push 序列、无真实 call/分支、写入未修改
  // 入口 RAX，且槽在所有直接 load 前必被初始化时，才允许删除该 store，
  // 保留 RSP -= 8 的栈槽分配。
  bool computePrologueRaxEntryPadDroppable(llvm::StoreInst *store) {
    if (F.getParent() == nullptr || Layout.getPointerSize() != 8 ||
        Abi.StackPointerRegister != "RSP" || Abi.StackShift != 8) {
      return false;
    }
    for (const NativeAbiParamEntry &input : Abi.Inputs) {
      if (input.Storage.Kind == NativeAbiStorageKind::Register &&
          input.Storage.Name == "RAX") {
        return false;
      }
    }
    auto record = PushRecordByStore.find(store);
    if (record == PushRecordByStore.end() ||
        record->second.Register != "RAX") {
      return false;
    }
    if (F.empty() || !llvm::pred_empty(&F.getEntryBlock()) ||
        store->getParent() != &F.getEntryBlock()) {
      return false;
    }
    llvm::BasicBlock &entry = F.getEntryBlock();
    auto *valueLoad = llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
    if (valueLoad == nullptr || valueLoad->isVolatile() ||
        valueLoad->isAtomic() || valueLoad->getParent() != &entry ||
        !valueLoad->comesBefore(store) ||
        !isRegisterGlobal(valueLoad->getPointerOperand()) ||
        registerNameOf(valueLoad->getPointerOperand()) != "RAX") {
      return false;
    }
    bool sawCalleeSavedPush = false;
    for (llvm::Instruction &inst : entry) {
      if (&inst == store) {
        break;
      }
      if (inst.isTerminator()) {
        return false;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (!isLifterHelper(*call) ||
            instructionWritesRegister(inst, "RAX")) {
          return false;
        }
        continue;
      }
      if (auto *storeInst = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (isRegisterGlobal(storeInst->getPointerOperand()) &&
            registerNameOf(storeInst->getPointerOperand()) == SPName) {
          auto before = Addresses.stackPointerBefore(*storeInst);
          auto after =
              Addresses.addressForIntegerValue(storeInst->getValueOperand());
          if (!before || !after || before->Kind != after->Kind ||
              before->Base != after->Base) {
            return false;
          }
          const __int128 diff =
              static_cast<__int128>(after->Offset) -
              static_cast<__int128>(before->Offset);
          if (diff != -8) {
            return false;
          }
          continue;
        }
        auto push = PushRecordByStore.find(storeInst);
        if (push != PushRecordByStore.end() &&
            !push->second.Register.empty() &&
            CalleeSaved.count(push->second.Register) != 0) {
          sawCalleeSavedPush = true;
          continue;
        }
        return false;
      }
      if (instructionWritesRegister(inst, "RAX")) {
        return false;
      }
      if (auto *rmw = llvm::dyn_cast<llvm::AtomicRMWInst>(&inst)) {
        if (isRegisterGlobal(rmw->getPointerOperand()) &&
            registerNameOf(rmw->getPointerOperand()) == "RAX") {
          return false;
        }
      }
      if (auto *cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&inst)) {
        if (isRegisterGlobal(cmpxchg->getPointerOperand()) &&
            registerNameOf(cmpxchg->getPointerOperand()) == "RAX") {
          return false;
        }
      }
    }
    if (!sawCalleeSavedPush) {
      return false;
    }
    if (F.isVarArg() || F.hasMetadata("notdec.vararg") ||
        isPreFrameSysVVarArgFunction(F, Addresses)) {
      return false;
    }
    NativeStackAddress pad = addressFromKey(record->second.Key);
    return padSlotLoadsAlwaysInitialized(pad, record->second.Key);
  }

  bool canDropPrologueRaxEntryPadStore(llvm::StoreInst *store) {
    if (store == nullptr || store != ProloguePadPush) {
      return false;
    }
    if (PrologueRaxPadDropCache) {
      return *PrologueRaxPadDropCache;
    }
    bool droppable = computePrologueRaxEntryPadDroppable(store);
    PrologueRaxPadDropCache = droppable;
    if (TraceFunction == F.getName()) {
      llvm::errs() << "PROLOGUE_RAX_PAD " << F.getName()
                   << " droppable=" << (droppable ? 1 : 0) << "\n";
    }
    return droppable;
  }

  // 序言补位槽未被触碰且未逃逸：多条顺序调用放宽路径（record.Blocked 或
  // 到达定义不唯一为补位 push）的专用护栏。全部满足才允许把跨调用的
  // 尾声 pop 与序言补位 push 成对消除：
  //   1) 除补位 push 本身外，函数内没有任何 store（普通/原子）重叠
  //      [padOff, padOff + 8)；
  //   2) 没有非 lifter helper 调用把该槽纳入 outgoing 参数区，也没有
  //      调用点在 SP 高于该槽（Offset > padOff，与补位槽同层或在其上）
  //      时发生；
  //   3) 该槽地址没有逃逸：任何分类落在槽内的值若被用作普通 load/store
  //      指针之外的用途（如 call 实参、store 的 value（写回 @RSP 的 SP
  //      跟踪除外）、ret 操作数、inttoptr 后非纯访存指针用途），返回 false。
  //      常量加减、比较、phi/select/bitcast/gep 只是派生/汇合，继续在
  //      最终落点处审查。
  bool prologuePadSlotUntouchedAndUnescaped(int64_t padOff,
                                            const SlotKey &padKey) {
    NativeStackAddress pad = addressFromKey(padKey);
    if (pad.Offset != padOff) {
      return false;
    }
    std::optional<NativeStackAddress> padHigh =
        nativeStackAddressWithOffset(pad, 8);
    if (!padHigh) {
      return false;
    }
    auto addressInPadRange = [&](const NativeStackAddress &address,
                                 uint64_t size) {
      if (address.Kind != pad.Kind || address.Base != pad.Base) {
        return false;
      }
      if (size == 0) {
        return true;
      }
      return overlapsRange(address.Offset, size, padOff, padOff + 8);
    };
    // 1) 槽内写入：只有补位 push 自己可以写这个槽。
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      llvm::Value *pointer = nullptr;
      uint64_t size = 0;
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store == ProloguePadPush) {
          continue;
        }
        pointer = store->getPointerOperand();
        size = storeSizeOf(store->getValueOperand()->getType());
      } else if (auto *rmw =
                     llvm::dyn_cast<llvm::AtomicRMWInst>(&inst)) {
        pointer = rmw->getPointerOperand();
        size = storeSizeOf(rmw->getValOperand()->getType());
      } else if (auto *cmpxchg =
                     llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&inst)) {
        pointer = cmpxchg->getPointerOperand();
        size = storeSizeOf(cmpxchg->getCompareOperand()->getType());
      } else {
        continue;
      }
      if (auto address = Addresses.addressForPointer(pointer)) {
        if (addressInPadRange(*address, size)) {
          return false;
        }
      }
    }
    // 2) 调用点：补位槽不能落在任何调用的 outgoing 区里，调用点 SP 也
    //    不能高于补位槽。
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || isLifterHelper(*call)) {
        continue;
      }
      auto regionIt = OutgoingRegionKeys.find(call);
      if (regionIt != OutgoingRegionKeys.end() &&
          std::find(regionIt->second.begin(), regionIt->second.end(),
                    padKey) != regionIt->second.end()) {
        return false;
      }
      if (auto sp = Addresses.stackPointerBefore(*call)) {
        if (sp->Kind == pad.Kind && sp->Base == pad.Base &&
            sp->Offset > padOff) {
          return false;
        }
      }
    }
    // 3) 地址逃逸：落在槽内的值只能作本槽普通 load/store 指针（或 SP
    //    跟踪写回、常量算术、比较与汇合派生）。
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      for (unsigned index = 0; index < inst.getNumOperands(); ++index) {
        llvm::Value *operand = inst.getOperand(index);
        if (!valueInRegion(operand, pad, *padHigh)) {
          continue;
        }
        if (llvm::isa<llvm::LoadInst>(&inst) &&
            index == llvm::LoadInst::getPointerOperandIndex()) {
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          if (index == llvm::StoreInst::getPointerOperandIndex()) {
            continue;
          }
          if (isStackPointerValue(store->getPointerOperand())) {
            continue;
          }
          return false;
        }
        if (llvm::isa<llvm::PHINode>(&inst) ||
            llvm::isa<llvm::SelectInst>(&inst) ||
            llvm::isa<llvm::BitCastInst>(&inst) ||
            llvm::isa<llvm::AddrSpaceCastInst>(&inst) ||
            llvm::isa<llvm::GetElementPtrInst>(&inst) ||
            llvm::isa<llvm::ICmpInst>(&inst)) {
          continue;
        }
        if (auto *binary =
                llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
          if ((binary->getOpcode() == llvm::Instruction::Add ||
               binary->getOpcode() == llvm::Instruction::Sub) &&
              llvm::isa<llvm::ConstantInt>(
                  binary->getOperand(1 - index))) {
            continue;
          }
          return false;
        }
        if (auto *intToPtr =
                llvm::dyn_cast<llvm::IntToPtrInst>(&inst)) {
          if (!intToPtrOnlyMemoryPointer(*intToPtr)) {
            return false;
          }
          continue;
        }
        return false;
      }
    }
    return true;
  }

  // 序言补位槽的尾声回收：补位 push 自己那格在 return 前被 pop 回一个死
  // 寄存器时，pop 与 push 是一对纯对齐操作。只有下列条件全部满足才放行：
  //   1) 序言补位存在且未被成对定点取消；
  //   2) pop 与该补位精确同槽；或补位是唯一到达定义且没有更早 call 截断；
  //      放宽路径（被更早 call 截断/定义不唯一）须同时满足：补位 push 在
  //      入口块、已知到达定义若非空全是补位 push 本身、且补位槽未被触碰
  //      也未逃逸（prologuePadSlotUntouchedAndUnescaped）；
  //   3) pop 目标不是 callee-saved；
  //   4) 确实是 pop（`@RSP += 8`），不是 `mov (%rsp), %reg`；
  //   5) 尾声是 return，且写回到 return 之间没有真实调用、没有读该寄存器；
  //      ABI 返回寄存器（RAX/RDX）同寄存器且未被覆写时保守保留。
  bool isProloguePadEpilogueReclaim(
      const PopRecord &record,
      const llvm::SmallPtrSetImpl<llvm::StoreInst *> &defs) {
    if (ProloguePadPush == nullptr || PadPushSet.count(ProloguePadPush) == 0) {
      return false;
    }
    auto prologue = PushRecordByStore.find(ProloguePadPush);
    if (prologue == PushRecordByStore.end() ||
        prologue->second.Register.empty()) {
      return false;
    }
    if (record.Key != prologue->second.Key || record.Unresolved) {
      return false;
    }
    const bool strictSingleDef = !record.Blocked && defs.size() == 1 &&
                                 defs.count(ProloguePadPush) == 1;
    if (!strictSingleDef) {
      // 函数含多条顺序调用时，到达定义反向搜索会被更早的 call 截断
      //（record.Blocked、defs 为空），原严格路径必然误拒绝。放宽截断，
      // 但要求补位 push 就在入口块、已知到达定义（若非空）全是它本身，
      // 且补位槽在整个函数里既未被其它 store 触碰、也未逃逸/未被任何
      // 调用纳入 outgoing 区。
      if (F.empty() || ProloguePadPush->getParent() != &F.getEntryBlock()) {
        return false;
      }
      for (llvm::StoreInst *def : defs) {
        if (def != ProloguePadPush) {
          return false;
        }
      }
      if (!prologuePadSlotUntouchedAndUnescaped(
              prologue->second.Offset, prologue->second.Key)) {
        return false;
      }
    }
    if (CalleeSaved.count(record.Register) != 0) {
      return false;
    }
    if (!hasPopStackAdjustment(record)) {
      return false;
    }

    llvm::BasicBlock *block = record.Load->getParent();
    llvm::Instruction *terminator = block ? block->getTerminator() : nullptr;
    if (terminator == nullptr) {
      return false;
    }
    llvm::BasicBlock *returnBlock = nullptr;
    if (llvm::isa<llvm::ReturnInst>(terminator)) {
      returnBlock = block;
    } else if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(terminator);
               branch != nullptr && branch->isUnconditional()) {
      // lifter 常把所有 return 汇到只含 ret 的 common.ret；穿透这种直接
      // 跳转不会引入任何可观察行为。
      llvm::BasicBlock *successor = branch->getSuccessor(0);
      if (successor != nullptr &&
          llvm::isa<llvm::ReturnInst>(successor->getTerminator())) {
        bool onlyPhisAndRet = true;
        for (llvm::Instruction &inst : *successor) {
          if (!llvm::isa<llvm::PHINode>(inst) &&
              !llvm::isa<llvm::ReturnInst>(inst)) {
            onlyPhisAndRet = false;
            break;
          }
        }
        if (onlyPhisAndRet) {
          returnBlock = successor;
        }
      }
    }
    if (returnBlock == nullptr) {
      return false;
    }

    bool overwritten = false;
    bool reachedReturn = false;
    auto inspectEpilogue = [&](llvm::Instruction &inst) -> int {
      if (llvm::isa<llvm::ReturnInst>(inst)) {
        reachedReturn = true;
        return 1;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (isRegisterGlobal(store->getPointerOperand()) &&
            registerNameOf(store->getPointerOperand()) == record.Register) {
          std::optional<uint64_t> overwriteBytes = fixedStoreBytes(
              Layout, store->getValueOperand()->getType());
          std::optional<uint64_t> poppedBytes = fixedStoreBytes(
              Layout,
              record.RegisterStore->getValueOperand()->getType());
          if (!overwriteBytes || !poppedBytes ||
              *overwriteBytes < *poppedBytes) {
            return 0;
          }
          // 全宽覆写之后 pop 出来的旧值已死，后续读到的不是它。
          overwritten = true;
          return 1;
        }
        return 0;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (isRegisterGlobal(load->getPointerOperand()) &&
            registerNameOf(load->getPointerOperand()) == record.Register) {
          return -1;
        }
        return 0;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        return 0;
      }
      if (!isLifterHelper(*call)) {
        return -1;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && !call->arg_empty() &&
          callee->getName().starts_with("notdec.partial_read.") &&
          isRegisterGlobal(call->getArgOperand(0)) &&
          registerNameOf(call->getArgOperand(0)) == record.Register) {
        return -1;
      }
      return 0;
    };
    for (llvm::Instruction *inst = record.RegisterStore->getNextNode();
         inst != nullptr && !reachedReturn; inst = inst->getNextNode()) {
      int verdict = inspectEpilogue(*inst);
      if (verdict < 0) {
        return false;
      }
    }
    if (!reachedReturn && returnBlock != block) {
      for (llvm::Instruction &inst : *returnBlock) {
        int verdict = inspectEpilogue(inst);
        if (verdict < 0) {
          return false;
        }
        if (reachedReturn) {
          break;
        }
      }
    }
    if (!reachedReturn) {
      return false;
    }

    if (!overwritten && (record.Register == "RAX" || record.Register == "RDX") &&
        record.Register == prologue->second.Register) {
      // `push %rax; ...; pop %rax; ret` / `push %rdx; ...; pop %rdx; ret`：
      // 可能是真实保存返回值再弹回，保守保留。
      return false;
    }
    if (!overwritten && record.Register == "RAX" &&
        hasLocalWriteBeforeProloguePad(prologue->second.Register)) {
      return false;
    }
    return true;
  }

  // pop 的值是否可能是它自己寄存器的旧值：看“到达 pop 的那些 call”处该槽的
  // 到达定义里有没有同寄存器的非补位 push。补位 push、常量、别的寄存器都说明
  // pop 的目标寄存器是死的，可以删。没有 call 时看 pop 自己的到达定义（本地
  // spill/restore 或序言补位）。
  void decideReclaims() {
    for (PopRecord &record : PendingReclaims) {
      const bool trace = TraceFunction == F.getName();
      auto tracePop = [&](llvm::StringRef verdict, unsigned calls,
                          unsigned defs) {
        if (!trace) {
          return;
        }
        llvm::errs() << "PADPOP " << F.getName()
                     << " off=" << record.Offset << " reg=" << record.Register
                     << " calls=" << calls << " defs=" << defs << " "
                     << verdict << "\n";
      };
      if (PrologueSaveSlots.count(record.Key) != 0) {
        // 真实 callee-saved restore。
        ++Summary.ReclaimSameRegisterSkipped;
        tracePop("keep=prologue-save", 0, 0);
        continue;
      }
      ReachingCalls reaching = collectReachingCalls(*record.Load);
      if (reaching.Unresolved) {
        record.Unresolved = true;
        ++Summary.ReclaimUnresolvedKept;
        tracePop("keep=reaching-unresolved", reaching.Calls.size(), 0);
        continue;
      }
      llvm::SmallPtrSet<llvm::StoreInst *, 8> defs;
      if (reaching.Calls.empty()) {
        SlotDefs local =
            collectDefs(addressFromKey(record.Key), *record.Load);
        if (local.Unresolved) {
          record.Unresolved = true;
          ++Summary.ReclaimUnresolvedKept;
          tracePop("keep=local-unresolved", 0, local.Stores.size());
          continue;
        }
        record.Blocked = local.BlockedByCall;
        for (llvm::StoreInst *store : local.Stores) {
          defs.insert(store);
        }
      } else {
        for (llvm::CallBase *call : reaching.Calls) {
          SlotDefs callDefs = defsAt(call, record.Key);
          if (callDefs.Unresolved) {
            record.Unresolved = true;
            break;
          }
          if (callDefs.BlockedByCall) {
            record.Blocked = true;
          }
          for (llvm::StoreInst *store : callDefs.Stores) {
            defs.insert(store);
          }
        }
        if (record.Unresolved) {
          ++Summary.ReclaimUnresolvedKept;
          tracePop("keep=defs-unresolved", reaching.Calls.size(), 0);
          continue;
        }
      }
      record.Defs.assign(defs.begin(), defs.end());
      bool keep = false;
      for (llvm::StoreInst *store : defs) {
        auto found = PushRecordByStore.find(store);
        if (found == PushRecordByStore.end() ||
            found->second.Register.empty()) {
          continue;
        }
        if (PadPushSet.count(store) != 0) {
          // 已认定是补位 push：槽里的值不是目标寄存器的旧值。
          continue;
        }
        if (found->second.Register == record.Register) {
          keep = true;
          break;
        }
      }
      if (!keep && record.Blocked &&
          hasSameRegisterPushAt(record.Key, record.Register)) {
        // 被更早的 call 截断的路径上可能还有真实 save/restore，保守保留。
        keep = true;
      }
      if (keep) {
        ++Summary.ReclaimSameRegisterSkipped;
        tracePop("keep=same-reg", reaching.Calls.size(), defs.size());
        continue;
      }
      // 槽必须落在**这个 pop 自己到达的某个调用点**的 outgoing 参数区里，
      // 才可能是“调用后回收栈参数/补位槽”的 pop。区外的栈顶 load 是局部
      // 变量重载（例如 `mov rdi,[rsp]`），它的目标寄存器在调用后还要用，
      // 删掉会让 RDI 失去定义、被误判成 callee 的返回槽。见 header 的不变式。
      bool inOutgoingRegion = false;
      for (llvm::CallBase *call : reaching.Calls) {
        auto regionIt = OutgoingRegionKeys.find(call);
        if (regionIt == OutgoingRegionKeys.end()) {
          continue;
        }
        if (std::find(regionIt->second.begin(), regionIt->second.end(),
                      record.Key) != regionIt->second.end()) {
          inOutgoingRegion = true;
          break;
        }
      }
      if (!inOutgoingRegion) {
        // 序言补位槽不在任何调用点的 outgoing 区里，但它的尾声 pop 仍然是
        // 可与序言 push 成对消除的纯对齐操作。
        if (isProloguePadEpilogueReclaim(record, defs)) {
          tracePop("rewrite=prologue-reclaim", reaching.Calls.size(),
                   defs.size());
          record.Rewrite = true;
          continue;
        }
        ++Summary.ReclaimNonOutgoingKept;
        tracePop("keep=non-outgoing", reaching.Calls.size(), defs.size());
        continue;
      }
      tracePop("rewrite", reaching.Calls.size(), defs.size());
      record.Rewrite = true;
    }
  }

  // 纵深防御：序言补位槽若落在任何真实调用的 outgoing 栈实参区，或落在
  // callee 可能读取的栈实参范围内，callee 会读取该槽，绝不能当作补位删除。
  void unmarkUnsafeProloguePadPush() {
    if (ProloguePadPush == nullptr ||
        PadPushSet.count(ProloguePadPush) == 0) {
      return;
    }
    auto found = PushRecordByStore.find(ProloguePadPush);
    if (found == PushRecordByStore.end()) {
      return;
    }
    const SlotKey padKey = found->second.Key;
    const int64_t padOff = found->second.Offset;
    const NativeStackAddress pad = addressFromKey(padKey);
    bool revoke = false;
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || isLifterHelper(*call)) {
        continue;
      }
      std::optional<NativeStackAddress> sp =
          Addresses.stackPointerBefore(*call);
      if (!sp || sp->Kind != pad.Kind || sp->Base != pad.Base) {
        continue;
      }
      if (sp->Offset > padOff) {
        continue;
      }
      const __int128 difference =
          static_cast<__int128>(padOff) - static_cast<__int128>(sp->Offset);
      if (difference < 0 ||
          difference >
              static_cast<__int128>(std::numeric_limits<int64_t>::max())) {
        // 差值溢出：保守撤销序言补位。
        revoke = true;
        break;
      }
      const uint64_t offsetFromCallSp = static_cast<uint64_t>(difference);
      llvm::Function *callee = call->getCalledFunction();
      const CalleeStackInfo *info = nullptr;
      if (callee != nullptr) {
        auto infoIt = CalleeInfo.find(callee);
        if (infoIt != CalleeInfo.end()) {
          info = &infoIt->second;
        }
      }
      if (info != nullptr && info->Known) {
        // Known 时 info->Bytes 是内部 callee 实际读取栈实参字节数的下界：
        // 即使 !ExactUpperBound，落在 [0, Bytes) 内也一定会读出该槽。
        if (offsetFromCallSp < info->Bytes) {
          revoke = true;
          break;
        }
      }
      // 调用点提示或外部原型给出精确栈实参字节数时，同样按精确 D 撤销。
      std::optional<uint64_t> stackBytes =
          hintedCallsiteStackBytes(*call, Options);
      if (!stackBytes && callee != nullptr && callee->isDeclaration()) {
        if (const NativeExternalPrototype *proto =
                lookupPadExternalPrototype(Options, callee->getName())) {
          stackBytes = externalPrototypeFixedStackBytesForPad(*proto);
        }
      }
      if (stackBytes && offsetFromCallSp < *stackBytes) {
        revoke = true;
        break;
      }
      // 无已知栈实参字节数的未知外部/间接调用不因 offsetFromCallSp == 0
      // 撤销：真实 GCC -Os 序言补位（如 push %rbx; push %rcx; call ext1）
      // 天然位于调用点栈顶，由 identifyProloguePad() 的序言区与成对规则守卫。
    }
    if (revoke && PadPushSet.erase(ProloguePadPush)) {
      ++Summary.PairUnmarkedPushes;
      if (TraceFunction == F.getName()) {
        llvm::errs() << "PADUNMARK " << F.getName() << " off=" << padOff
                     << " witness=prologue-callee-stack-args\n";
      }
    }
  }

  // 成对定点：补位 push 和回收 pop 必须同生共死。
  //   - 有存活 load 的补位 push 取消；
  //   - 因补位 push 被取消而失去依据的 pop 也取消。
  void applyPairFixpoint() {
    const bool trace = TraceFunction == F.getName();
    std::map<llvm::LoadInst *, PopRecord *> byLoad;
    for (PopRecord &record : PendingReclaims) {
      byLoad[record.Load] = &record;
    }
    constexpr unsigned MaxIterations = 8;
    for (unsigned iteration = 0; iteration < MaxIterations; ++iteration) {
      bool changed = false;
      llvm::SmallPtrSet<llvm::LoadInst *, 32> rewrittenLoads;
      for (PopRecord &record : PendingReclaims) {
        if (record.Rewrite) {
          rewrittenLoads.insert(record.Load);
        }
      }
      std::vector<llvm::StoreInst *> toUnmark;
      for (llvm::StoreInst *store : PadPushSet) {
        auto found = PushRecordByStore.find(store);
        if (found == PushRecordByStore.end()) {
          continue;
        }
        auto loads = LoadsBySlot.find(found->second.Key);
        if (loads == LoadsBySlot.end()) {
          continue;
        }
        for (llvm::LoadInst *load : loads->second) {
          if (rewrittenLoads.count(load) != 0) {
            continue;
          }
          if (store == ProloguePadPush &&
              canDropPrologueRaxEntryPadStore(store)) {
            // RAX 入口补位槽的所有直接 load 都在局部 store / 传出 call
            // 之后，push 携带的入口 RAX 从未被观察：即使这个 load 不是
            // 可回收 pop（例如 mov (%rsp),%r13），也不能撤销序言 push。
            continue;
          }
          auto pop = byLoad.find(load);
          if (pop != byLoad.end()) {
            PopRecord *record = pop->second;
            // 只有确实出现在这个 pop 已知到达定义里的 pad 才可能被它读到。
            // 别的调用点的 pad 不会因为这个 pop 保留；Unresolved/Blocked 的
            // 路径最多让 pop 读到 don't-care 值，pop 的目标寄存器是死的。
            // 但序言多调用放宽路径下，被更早 call 截断（Blocked/Unresolved）
            // 的保留 pop 在 store 为序言补位（ProloguePadPush）时仍可能读到
            // 本槽的序言 pad（定义搜索在 call 处停步、根本没走到 pad），此时
            // 必须连带取消 pad，不能只留 pop 读未定义槽；该护栏仅适用于
            // ProloguePadPush，调用点补位 store 不适用。
            if (std::find(record->Defs.begin(), record->Defs.end(), store) !=
                    record->Defs.end()) {
              if (trace) {
                llvm::errs() << "PADUNMARK " << F.getName()
                             << " off=" << std::get<2>(found->second.Key)
                             << " witness=kept-pop bb="
                             << load->getParent()->getName() << "\n";
              }
              toUnmark.push_back(store);
              break;
            }
            if (store == ProloguePadPush &&
                (record->Blocked || record->Unresolved) &&
                record->Key == found->second.Key) {
              if (trace) {
                llvm::errs() << "PADUNMARK " << F.getName()
                             << " off=" << std::get<2>(found->second.Key)
                             << " witness=kept-blocked-pop bb="
                             << load->getParent()->getName() << "\n";
              }
              toUnmark.push_back(store);
              break;
            }
            continue;
          }
          // 不是可删除的 pop：这个 store 一定可观察。
          if (trace) {
            llvm::errs() << "PADUNMARK " << F.getName()
                         << " off=" << std::get<2>(found->second.Key)
                         << " witness=non-pop bb="
                         << load->getParent()->getName() << " inst=";
            load->print(llvm::errs());
            llvm::errs() << "\n";
          }
          toUnmark.push_back(store);
          break;
        }
      }
      for (llvm::StoreInst *store : toUnmark) {
        if (PadPushSet.erase(store)) {
          ++Summary.PairUnmarkedPushes;
          changed = true;
        }
      }
      for (PopRecord &record : PendingReclaims) {
        if (!record.Rewrite) {
          continue;
        }
        for (llvm::StoreInst *def : record.Defs) {
          auto found = PushRecordByStore.find(def);
          if (found == PushRecordByStore.end() ||
              found->second.Register.empty()) {
            continue;
          }
          if (PadPushSet.count(def) == 0 &&
              found->second.Register == record.Register) {
            record.Rewrite = false;
            ++Summary.PairUnrewrittenPops;
            changed = true;
            break;
          }
        }
      }
      if (!changed) {
        break;
      }
    }
    PendingCallsitePushes.clear();
    for (llvm::StoreInst *store : CallsitePadPushes) {
      if (store == ProloguePadPush || PadPushSet.count(store) == 0) {
        continue;
      }
      PendingCallsitePushes.push_back(store);
    }
    PendingProloguePushes.clear();
    if (ProloguePadPush != nullptr && PadPushSet.count(ProloguePadPush) != 0) {
      PendingProloguePushes.push_back(ProloguePadPush);
    }
  }

  static bool isRegisterGlobalUser(const llvm::LoadInst *load) {
    for (const llvm::User *user : load->users()) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(user);
      if (store != nullptr && isRegisterGlobal(store->getPointerOperand())) {
        return true;
      }
    }
    return false;
  }

  void applyRewrites() {
    llvm::SmallPtrSet<llvm::Instruction *, 32> applied;
    for (llvm::StoreInst *store : PendingCallsitePushes) {
      if (!applied.insert(store).second || store->getParent() == nullptr) {
        continue;
      }
      llvm::Value *value = store->getValueOperand();
      llvm::Value *pointer = store->getPointerOperand();
      store->eraseFromParent();
      ++Summary.PadPushesRewritten;
      llvm::RecursivelyDeleteTriviallyDeadInstructions(value);
      llvm::RecursivelyDeleteTriviallyDeadInstructions(pointer);
    }
    for (llvm::StoreInst *store : PendingProloguePushes) {
      if (!applied.insert(store).second || store->getParent() == nullptr) {
        continue;
      }
      llvm::Value *value = store->getValueOperand();
      llvm::Value *pointer = store->getPointerOperand();
      store->eraseFromParent();
      ++Summary.ProloguePadsRewritten;
      llvm::RecursivelyDeleteTriviallyDeadInstructions(value);
      llvm::RecursivelyDeleteTriviallyDeadInstructions(pointer);
    }
    {
      // 先擦除全部 clobbered store，再统一删死值：fp80 双 push 可能共享
      // 同一条 CSE load，逐条删时第一条的 load 仍有 1 个 user 删不掉。
      std::vector<llvm::Value *> deadValues;
      std::vector<llvm::Value *> deadPointers;
      llvm::SmallPtrSet<llvm::Value *, 32> seenValues;
      llvm::SmallPtrSet<llvm::Value *, 32> seenPointers;
      for (llvm::StoreInst *store : PendingClobberedPushes) {
        if (!applied.insert(store).second || store->getParent() == nullptr) {
          continue;
        }
        if (seenValues.insert(store->getValueOperand()).second) {
          deadValues.push_back(store->getValueOperand());
        }
        if (seenPointers.insert(store->getPointerOperand()).second) {
          deadPointers.push_back(store->getPointerOperand());
        }
        store->eraseFromParent();
        ++Summary.ClobberedPadPushesRewritten;
      }
      for (llvm::Value *value : deadValues) {
        llvm::RecursivelyDeleteTriviallyDeadInstructions(value);
      }
      for (llvm::Value *pointer : deadPointers) {
        llvm::RecursivelyDeleteTriviallyDeadInstructions(pointer);
      }
    }
    for (PopRecord &record : PendingReclaims) {
      if (!record.Rewrite) {
        continue;
      }
      if (record.RegisterStore->getParent() == nullptr ||
          record.Load->getParent() == nullptr) {
        continue;
      }
      llvm::Value *pointer = record.Load->getPointerOperand();
      record.RegisterStore->eraseFromParent();
      record.Load->eraseFromParent();
      ++Summary.ReclaimLoadsRewritten;
      llvm::RecursivelyDeleteTriviallyDeadInstructions(pointer);
    }
    for (const CandPop &record : PendingClobberedReclaims) {
      if (applied.count(record.RegStore) != 0 ||
          applied.count(record.Load) != 0 ||
          record.RegStore->getParent() == nullptr ||
          record.Load->getParent() == nullptr) {
        continue;
      }
      applied.insert(record.RegStore);
      applied.insert(record.Load);
      llvm::Value *pointer = record.Load->getPointerOperand();
      record.RegStore->eraseFromParent();
      record.Load->eraseFromParent();
      ++Summary.ReclaimLoadsRewritten;
      llvm::RecursivelyDeleteTriviallyDeadInstructions(pointer);
    }
  }

  llvm::Function &F;
  llvm::GlobalVariable *SP;
  llvm::StringRef SPName;
  const NativeAbiSpec &Abi;
  const std::map<const llvm::Function *, CalleeStackInfo> &CalleeInfo;
  const std::map<const llvm::Function *, CalleeClobberInfo> &ClobberInfo;
  const NativeStackPadSlotOptions &Options;
  NativeStackPadSlotSummary &Summary;
  NativeStackAddressAnalysis Addresses;
  const llvm::DataLayout &Layout;
  std::set<std::string> CalleeSaved;

public:
  void setCalleeSaved(std::set<std::string> registers) {
    CalleeSaved = std::move(registers);
  }

private:
  std::string TraceFunction;
  std::map<SlotKey, std::vector<llvm::LoadInst *>> LoadsBySlot;
  std::map<SlotKey, std::vector<llvm::StoreInst *>> PushesBySlot;
  std::map<llvm::StoreInst *, PushRecord> PushRecordByStore;
  std::map<std::pair<const llvm::CallBase *, SlotKey>, SlotDefs> DefsCache;
  std::map<std::pair<const llvm::Function *, std::string>, bool>
      LeafWithoutRegReadCache;
  std::set<SlotKey> PrologueSaveSlots;
  // 每个已知 D 的调用点的 outgoing 参数区里所有 8 字节槽。
  // 回收 pop 只可能从它自己到达的那个调用的 outgoing 区里读；区外的栈顶
  // load 是局部变量重载。按调用点分开存，避免把“某个 D=8 调用点的槽”
  // 误用到同地址的另一个 D=0 调用点后面。
  std::map<const llvm::CallBase *, std::vector<SlotKey>> OutgoingRegionKeys;
  llvm::SmallPtrSet<llvm::StoreInst *, 32> PadPushSet;
  llvm::SmallPtrSet<llvm::StoreInst *, 32> CallsitePadPushes;
  llvm::StoreInst *ProloguePadPush = nullptr;
  std::optional<bool> PrologueRaxPadDropCache;
  std::vector<llvm::StoreInst *> PendingCallsitePushes;
  std::vector<llvm::StoreInst *> PendingProloguePushes;
  std::vector<llvm::StoreInst *> PendingClobberedPushes;
  std::vector<PopRecord> PendingReclaims;
  // load -> PopRecord 索引（collectReclaimCandidates 末尾建立；元素只改
  // 字段不增删，指针稳定）。供 isDeadPadReclaim 复用已定稿的 Rewrite 结论。
  std::map<llvm::LoadInst *, PopRecord *> PopRecordByLoad;
  // fp80 双 push 的值 load（可能是两条 store 共享的同一条 CSE load）：
  // 删除 store 后应一并消失，共归纳不动点里也忽略对它的读。
  llvm::SmallPtrSet<llvm::LoadInst *, 16> Fp80ErasedPushLoads;
  // 共归纳不动点确认的外部 outgoing 回收 pop（见 CandPop）。
  std::vector<CandPop> PendingClobberedReclaims;
};

} // namespace

NativeStackPadSlotSummary
runNativeStackPadSlotPhase(llvm::Module &module,
                           const NativeStackPadSlotOptions &options) {
  NativeStackPadSlotSummary summary;
  std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module);
  if (!abi || abi->StackPointerRegister.empty()) {
    return summary;
  }
  // 只支持 x86-64 SysV：8 字节 push/pop、call 点 16 字节对齐、caller 清栈。
  // 32 位 i386（ESP/StackShift=4）等不能用 `D % 16 == 8` 和 8 字节槽模型。
  // 注意不能拿 ABI 的 `extrapop` 当判据：hexx64 的默认 cspec 标成 __stdcall、
  // extrapop=8，但实际是 x86-64 调用者清栈。用指针宽度 + RSP/StackShift 判。
  const bool isX86_64 = isX86_64SysVAbi(*abi) &&
                        abi->StackShift == 8 &&
                        module.getDataLayout().getPointerSize() == 8;
  if (!isX86_64) {
    ++summary.SkippedUnsupportedAbi;
    return summary;
  }
  // 调用方（NativeStackFrameRewrite）已经跑过 phase 0（帧指针 load 折叠），
  // 这里只做 pad 判定；如果还有无法解析的 RBP 读，computeCalleeStackInfo
  // 会把它标成 Incomplete 并跳过。
  llvm::GlobalVariable *stackPointer =
      findNativeStackPointerGlobal(module, abi->StackPointerRegister);
  if (stackPointer == nullptr) {
    return summary;
  }
  const llvm::DataLayout &layout = module.getDataLayout();
  const std::set<std::string> calleeSaved = calleeSavedRegisters(*abi);

  std::map<const llvm::Function *, CalleeStackInfo> calleeInfo;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    calleeInfo.emplace(&function,
                       computeCalleeStackInfo(function, stackPointer,
                                              abi->StackPointerRegister,
                                              abi->StackShift, layout,
                                              options));
  }

  // 沿纯尾调用边做单调不动点（max/OR），把 thunk 的 D 与保守标记传下去。
  // 环天然收敛：D 是"读到的最远偏移"的上确界，环里的成员各自贡献自己的
  // 读集，没有额外信息可以流进来，所以不需要为环单独标 Incomplete。
  // 传递必须在 pad 判定之前完成，否则 thunk 的 D 还是本地那个 0。
  std::vector<const llvm::Function *> tailThunks;
  for (const auto &entry : calleeInfo) {
    if (!entry.second.TailTargets.empty()) {
      tailThunks.push_back(entry.first);
    }
  }
  constexpr unsigned MaxPropagationRounds = 8;
  bool converged = false;
  std::set<const llvm::Function *> lastRoundChanged;
  auto recomputeExact = [](CalleeStackInfo &info) {
    const bool exact =
        info.Known && !info.Variadic && !info.Escaped && !info.Incomplete;
    if (exact == info.ExactUpperBound) {
      return false;
    }
    info.ExactUpperBound = exact;
    return true;
  };
  for (unsigned round = 0; round < MaxPropagationRounds; ++round) {
    bool changed = false;
    std::set<const llvm::Function *> changedThisRound;
    for (const llvm::Function *function : tailThunks) {
      CalleeStackInfo &info = calleeInfo[function];
      auto markChanged = [&]() {
        changed = true;
        changedThisRound.insert(function);
      };
      for (const auto &[target, offset] : info.TailTargets) {
        auto found = calleeInfo.find(target);
        if (found == calleeInfo.end()) {
          if (!info.Incomplete) {
            info.Incomplete = true;
            markChanged();
          }
          continue;
        }
        const CalleeStackInfo &callee = found->second;
        if (!callee.ExactUpperBound && !info.Incomplete) {
          info.Incomplete = true;
          markChanged();
        }
        if (callee.Variadic && !info.Variadic) {
          info.Variadic = true;
          markChanged();
        }
        if (callee.Escaped && !info.Escaped) {
          info.Escaped = true;
          markChanged();
        }
        if (callee.Incomplete && !info.Incomplete) {
          info.Incomplete = true;
          markChanged();
        }
        if (!callee.Known && info.Known) {
          info.Known = false;
          markChanged();
        }
        if (offset < 0) {
          // 尾跳点比 entry_sp 还低：栈实参的位置要整体下移，无法换算。
          if (!info.Incomplete) {
            info.Incomplete = true;
            markChanged();
          }
          continue;
        }
        const uint64_t shift = static_cast<uint64_t>(offset);
        if (callee.Bytes > std::numeric_limits<uint64_t>::max() - shift) {
          if (!info.Incomplete) {
            info.Incomplete = true;
            markChanged();
          }
          continue;
        }
        uint64_t shifted = callee.Bytes + shift;
        if (shifted > info.Bytes) {
          info.Bytes = shifted;
          markChanged();
        }
      }
      if (recomputeExact(info)) {
        markChanged();
      }
    }
    lastRoundChanged = std::move(changedThisRound);
    if (!changed) {
      converged = true;
      break;
    }
  }
  if (!converged) {
    for (const llvm::Function *function : lastRoundChanged) {
      CalleeStackInfo &info = calleeInfo[function];
      info.Incomplete = true;
      info.ExactUpperBound = false;
    }
  }
  // 不收敛时上面只标了最后一轮仍变化的 thunk；再做一次纯标记稳定化，
  // 确保长尾调用链上游（因轮数上限尚未收到 Incomplete）也清除
  // ExactUpperBound，避免把非精确 D 误当上界。
  for (size_t pass = 0; pass <= tailThunks.size(); ++pass) {
    bool changedExact = false;
    for (const llvm::Function *function : tailThunks) {
      CalleeStackInfo &info = calleeInfo[function];
      for (const auto &[target, offset] : info.TailTargets) {
        (void)offset;
        auto found = calleeInfo.find(target);
        if (found == calleeInfo.end() || !found->second.ExactUpperBound) {
          if (!info.Incomplete) {
            info.Incomplete = true;
            changedExact = true;
          }
        }
      }
      if (recomputeExact(info)) {
        changedExact = true;
      }
    }
    if (!changedExact) {
      break;
    }
  }
  for (auto &entry : calleeInfo) {
    recomputeExact(entry.second);
  }

  const std::map<const llvm::Function *, CalleeClobberInfo> clobberInfo =
      computeCalleeClobberInfo(module, options);

  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    ++summary.FunctionsSeen;
    uint64_t before = summary.PadPushesRewritten + summary.ProloguePadsRewritten +
                      summary.ClobberedPadPushesRewritten +
                      summary.ReclaimLoadsRewritten;
    FunctionProcessor processor(function, stackPointer,
                                abi->StackPointerRegister, *abi, calleeInfo,
                                clobberInfo, options, summary);
    processor.setCalleeSaved(calleeSaved);
    processor.run();
    uint64_t after = summary.PadPushesRewritten + summary.ProloguePadsRewritten +
                     summary.ClobberedPadPushesRewritten +
                     summary.ReclaimLoadsRewritten;
    if (after != before) {
      ++summary.FunctionsWithPads;
    }
  }
  warnUnmatchedNativeCallsiteHints(
      module, options.CallsiteHints, [](const NativeCallsiteHint &hint) {
        return hint.StackArgBytes.has_value() ||
               hint.VarArgIntArgs.has_value() ||
               hint.VarArgFloatArgs.has_value();
      });
  return summary;
}

void printNativeStackPadSlotSummary(const NativeStackPadSlotSummary &summary,
                                    llvm::raw_ostream &os) {
  os << "Native stack pad slots: functions=" << summary.FunctionsSeen
     << " with_pads=" << summary.FunctionsWithPads
     << " calls=" << summary.CallsSeen
     << " stack_pushes=" << summary.StackPushesSeen
     << " register_pushes=" << summary.RegisterPushesSeen
     << " skipped_unsupported_abi=" << summary.SkippedUnsupportedAbi
     << " pad_slots=" << summary.PadSlotsFound
     << " pad_pushes=" << summary.PadPushesFound
     << " pad_cross_block=" << summary.PadPushesCrossBlock
     << " pad_shared_defs=" << summary.PadPushesSharedDefs
     << " pad_defs_missing=" << summary.PadDefsMissing
     << " pad_defs_nonpush=" << summary.PadDefsNonPush
     << " pad_defs_unresolved=" << summary.PadDefsUnresolved
     << " pad_observed_skipped=" << summary.SkippedObservedPad
     << " pad_pushes_rewritten=" << summary.PadPushesRewritten
     << " clobbered_pad_pushes=" << summary.ClobberedPadPushesFound
     << " clobbered_pad_rewritten=" << summary.ClobberedPadPushesRewritten
     << " prologue_pads=" << summary.ProloguePadsFound
     << " prologue_rewritten=" << summary.ProloguePadsRewritten
     << " reclaims=" << summary.ReclaimLoadsFound
     << " reclaims_rewritten=" << summary.ReclaimLoadsRewritten
     << " reclaim_same_reg=" << summary.ReclaimSameRegisterSkipped
     << " reclaim_unresolved=" << summary.ReclaimUnresolvedKept
     << " reclaim_non_outgoing=" << summary.ReclaimNonOutgoingKept
     << " pair_unmarked_pushes=" << summary.PairUnmarkedPushes
     << " pair_unrewritten_pops=" << summary.PairUnrewrittenPops
     << " skipped_outgoing_escaped=" << summary.SkippedOutgoingEscaped
     << " skipped_no_sp=" << summary.SkippedNoStackPointer
     << " skipped_unknown_callee=" << summary.SkippedUnknownCallee
     << " skipped_incomplete_stack_inputs="
     << summary.SkippedIncompleteStackInputs
     << " skipped_variadic=" << summary.SkippedVariadicCallee
     << " skipped_escaped=" << summary.SkippedEscapedCallee
     << " skipped_multi_use=" << summary.SkippedMultiUse
     << " skipped_volatile=" << summary.SkippedVolatile << "\n";
}

} // namespace notdec::bin2llvm
