#include "notdec-bin2llvm/passes/vararg/NativeVarArgRewrite.h"

#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"
#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Local.h"

#include <algorithm>
#include <array>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

// 设计理念（native 侧"识别编译器生成的模式"统一遵循，见 AGENTS.md）：
//   1) 先读编译器自己的 lowering 代码，确定"编译器会生成什么"，再照着写匹配。
//      变参这边就是 LLVM 的 X86 LowerVASTART / LowerVAARG（X86ISelLowering.cpp
//      :26203 / :26261），必要时用 clang/llc 造 ground truth 对拍；
//   2) 用最少的代码匹配这些固定模式：不做通用数据流推断、不猜类型、不推广到
//      编译器不会生成的形态；
//   3) 每个模式要么完整命中并整体改写，要么整体放弃（保守跳过，绝不半改）；
//   4) 识别结果挂 metadata（这里是 !notdec.vararg），签名/调用点推断只读
//      metadata，匹配逻辑和消费方解耦；
//   5) "一次 va_start ↔ 一段以 ap 为 base 的 4 字段 store 序列"在编译器模型里是
//      1:1 的：clang 对每个 __builtin_va_start 都发一个 llvm.va_start、不做去重
//      （CGBuiltin.cpp EmitVAStartEnd），标准也允许同一 va_list 重新 va_start
//      （C11 7.16.1.3）。所以识别和改写都按"初始化点"计数：见到几段就还原几个
//      llvm.va_start，绝不合并（见 VaListWindow 的注释）。
namespace notdec::bin2llvm {
namespace {

// x86-64 SysV 的整数/向量参数寄存器顺序。lift 里向量寄存器建模成 ZMM（i512），
// 变参保存区里存的是低 128 位（XMM）。
constexpr std::array<llvm::StringRef, 6> GpArgOrder = {"RDI", "RSI", "RDX",
                                                       "RCX", "R8",  "R9"};
constexpr std::array<llvm::StringRef, 8> FloatArgOrder = {
    "ZMM0", "ZMM1", "ZMM2", "ZMM3", "ZMM4", "ZMM5", "ZMM6", "ZMM7"};

constexpr uint64_t GpSaveAreaSize = 48;
constexpr uint64_t FpSaveAreaSize = 128;
constexpr uint64_t VaListSize = 24;
constexpr uint64_t FpOffsetBase = 48;

constexpr llvm::StringRef VarArgMetadataName = "notdec.vararg";

const std::array<llvm::StringRef, 6> FlagRegisterNames = {"SF", "ZF", "PF",
                                                          "CF", "OF", "AF"};

int gpArgIndex(llvm::StringRef name) {
  for (size_t index = 0; index < GpArgOrder.size(); ++index) {
    if (GpArgOrder[index] == name) {
      return static_cast<int>(index);
    }
  }
  return -1;
}

int floatArgIndex(llvm::StringRef name) {
  for (size_t index = 0; index < FloatArgOrder.size(); ++index) {
    if (FloatArgOrder[index] == name) {
      return static_cast<int>(index);
    }
  }
  return -1;
}

bool isRegisterGlobal(const llvm::Value *value) {
  const auto *global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(
      value->stripPointerCasts());
  return global != nullptr && global->hasMetadata("notdec.register");
}

bool isFlagRegisterGlobal(const llvm::Value *value) {
  const auto *global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(
      value->stripPointerCasts());
  if (global == nullptr) {
    return false;
  }
  for (llvm::StringRef name : FlagRegisterNames) {
    if (global->getName() == name) {
      return true;
    }
  }
  return false;
}

// 把帧指针解析成 (alloca, 常量字节偏移)。只接受 alloca 本身和单下标 i8 GEP：
// 这正是 NativeStackFrameRewrite 之后帧访问的形态。
std::optional<std::pair<llvm::AllocaInst *, uint64_t>>
frameSlot(llvm::Value *pointer) {
  pointer = pointer->stripPointerCasts();
  if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(pointer)) {
    return std::make_pair(alloca, uint64_t{0});
  }
  auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer);
  if (gep == nullptr || gep->getNumOperands() != 2) {
    return std::nullopt;
  }
  auto *base = llvm::dyn_cast<llvm::AllocaInst>(
      gep->getPointerOperand()->stripPointerCasts());
  auto *index = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
  if (base == nullptr || index == nullptr) {
    return std::nullopt;
  }
  return std::make_pair(base, index->getZExtValue());
}

// 值经过 bitcast/trunc 之后是不是"读某个寄存器 global"（load 或 partial_read）。
llvm::Value *stripValueCasts(llvm::Value *value) {
  while (true) {
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      value = cast->getOperand(0);
      continue;
    }
    return value;
  }
}

// checked int64 偏移加减：畸形 IR 的极端常量不能触发 signed overflow。
std::optional<int64_t> checkedOffsetAdd(int64_t value, int64_t delta) {
  if ((delta > 0 &&
       value > std::numeric_limits<int64_t>::max() - delta) ||
      (delta < 0 &&
       value < std::numeric_limits<int64_t>::min() - delta)) {
    return std::nullopt;
  }
  return value + delta;
}

std::optional<int64_t> checkedOffsetSub(int64_t value, int64_t delta) {
  if ((delta > 0 &&
       value < std::numeric_limits<int64_t>::min() + delta) ||
      (delta < 0 &&
       value > std::numeric_limits<int64_t>::max() + delta)) {
    return std::nullopt;
  }
  return value - delta;
}

// pre/post-frame 统一的局部栈槽抽象：
//   - post-frame：Base 是 notdec_stack.native alloca，Offset 为帧内字节偏移；
//   - pre-frame：EntryStackPointer 的负偏移槽映射为 {nullptr, Offset}，
//     NativeFrame 槽映射为 {alloca, Offset}。
// 用 Base + Offset 共同作为槽身份，避免把不同 alloca / 入口栈坐标系混在一起。
struct LocalStackSlot {
  const llvm::Value *Base = nullptr;
  int64_t Offset = 0;

  bool operator==(const LocalStackSlot &other) const {
    return Base == other.Base && Offset == other.Offset;
  }

  bool operator!=(const LocalStackSlot &other) const {
    return !(*this == other);
  }

  bool operator<(const LocalStackSlot &other) const {
    if (Base != other.Base) {
      return std::less<const llvm::Value *>()(Base, other.Base);
    }
    return Offset < other.Offset;
  }
};

// 轻量槽 resolver：post-frame 包装 frameSlot()，pre-frame 包装
// NativeStackAddressAnalysis。两个回调分别对应内存指针与整型栈地址。
struct SysVSlotResolver {
  std::function<std::optional<LocalStackSlot>(llvm::Value *)> SlotForPointer;
  std::function<std::optional<LocalStackSlot>(llvm::Value *)> SlotForAddressInt;
  // 该整型值是否为 ABI 栈实参区地址（post-frame 精确要求 EntrySP+8；
  // pre-frame 接受 EntrySP+8*m, m>=1，兼容固定栈参数在变参之前）。
  std::function<bool(llvm::Value *)> IsEntryStackArgumentArea;
};

std::optional<LocalStackSlot> localStackSlotFromFrameSlot(llvm::Value *pointer) {
  std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot = frameSlot(pointer);
  if (!slot ||
      slot->second > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return std::nullopt;
  }
  return LocalStackSlot{slot->first, static_cast<int64_t>(slot->second)};
}

SysVSlotResolver makePostFrameSlotResolver(llvm::Function &function) {
  SysVSlotResolver resolver;
  resolver.SlotForPointer =
      [](llvm::Value *pointer) -> std::optional<LocalStackSlot> {
    return localStackSlotFromFrameSlot(pointer);
  };
  resolver.SlotForAddressInt =
      [](llvm::Value *value) -> std::optional<LocalStackSlot> {
    return localStackSlotFromFrameSlot(stripValueCasts(value));
  };
  auto stackAddresses =
      std::make_shared<std::optional<NativeStackAddressAnalysis>>();
  resolver.IsEntryStackArgumentArea =
      [&function, stackAddresses](llvm::Value *value) -> bool {
    llvm::Module *module = function.getParent();
    if (module == nullptr) {
      return false;
    }
    llvm::GlobalVariable *stackPointer =
        findNativeStackPointerGlobal(*module, "RSP");
    if (stackPointer == nullptr) {
      return false;
    }
    if (!stackAddresses->has_value()) {
      stackAddresses->emplace(function, stackPointer, "RSP");
    }
    std::optional<NativeStackAddress> overflow =
        (*stackAddresses)->addressForIntegerValue(value);
    return overflow.has_value() &&
           overflow->Kind == NativeStackAddressKind::EntryStackPointer &&
           overflow->Offset == 8;
  };
  return resolver;
}

// AL 测试的根：partial_read.i64.i8(@RAX, 0)（编译器 test al,al 的 lift 形态）。
bool isAlTestRoot(const llvm::Instruction &inst) {
  const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
  if (call == nullptr) {
    return false;
  }
  std::optional<NativeRegisterPartialReadInfo> read =
      parseNativeRegisterPartialRead(*call);
  return read.has_value() && read->Global != nullptr &&
         read->Global->getName() == "RAX" && read->ReadWidth == 8;
}

struct SaveStore {
  int Index = -1;
  LocalStackSlot Slot;
  llvm::Instruction *Store = nullptr;
  llvm::Instruction *Source = nullptr;
};

struct I32Store {
  LocalStackSlot Slot;
  uint64_t Value = 0;
  llvm::Instruction *Store = nullptr;
};

// 一个"被初始化的 va_list"（窗口）= 同一基本块里同一段 24 字节 va_list 槽上的
// 字段 store 集合。为什么这样划：编译器把每个 va_start 展开成"以 ap 为 base 的
// 固定 4 个字段 store"（后端 LowerVASTART，X86ISelLowering.cpp:26203-26258），
// 所以"同块 + [gp_offset, gp_offset+24)"就是这次 va_start 写的那个 va_list；
// 别的块写同一段槽是栈槽复用出去的其它变量，不算。
struct VaListWindow {
  llvm::BasicBlock *Block = nullptr;
  uint64_t GpOffset = 0;
  // 这个窗口上的初始化点，一个 gp_offset store 一次 va_start。为什么不按
  // (块, 槽) 去重成一个点：clang 对每个 __builtin_va_start 都发一个
  // llvm.va_start、不做去重（clang/lib/CodeGen/CGBuiltin.cpp EmitVAStartEnd），
  // 标准也允许 va_end 之后重新 va_start（C11 7.16.1.3），两个 va_list 复用同一个
  // 栈槽时它们的字段 store 会落进同一个窗口；这时必须各自还原成一个
  // llvm.va_start，否则中间那次重新初始化会被删掉（就是"半改写"）。
  std::vector<llvm::Instruction *> GpStores;
  std::vector<llvm::Instruction *> FieldStores;
  // 纯整型 SysV 序言（GCC 省略 XMM 保存区与 fp_offset）走精确三元组匹配：
  // FieldStores 就是 (gp_offset, overflow_arg_area, reg_save_area) 这 3 条
  // store，不再按块+槽范围扫描；改写时只删这三条，避免误删 va_arg 的推进写。
  bool IntegerOnly = false;
};

// -O3 会把前几个 GP 变参 va_arg 直接剥离成对保存区的 load。每一步记录那条
// 读和紧随其后的 gp_offset 推进写；Step 0（va_start 块里的第一条）没有推进写。
struct PeeledGpStep {
  llvm::LoadInst *Load = nullptr;
  llvm::StoreInst *GpBumpStore = nullptr;
};

struct FunctionPlan {
  llvm::Function *Function = nullptr;
  NativeVarArgInfo Info;
  LocalStackSlot Frame;
  std::vector<SaveStore> GpSaves;
  std::vector<SaveStore> XmmSaves;
  std::vector<VaListWindow> VaListWindows;
  std::vector<llvm::Instruction *> AlTestInstructions;
  llvm::LoadInst *PeeledStep0Load = nullptr;
  std::vector<PeeledGpStep> PeeledGpSteps;
};

// 同块唯一寄存器 store/load 中转剥离：value 若是 load @REG，则在 block 中
// 查找 load 之前对同一寄存器 global 的唯一 store，返回 store 的值（再剥
// cast）。找不到、有多个候选 store、或 load 的不是寄存器 global 时返回
// nullptr，调用方必须保守拒绝，不做内存数据流推断。
llvm::Value *unwrapSameBlockUniqueRegisterCopy(llvm::Value *value,
                                               llvm::BasicBlock *block) {
  value = stripValueCasts(value);
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    if (!isRegisterGlobal(load->getPointerOperand())) {
      return nullptr;
    }
    if (block == nullptr) {
      return nullptr;
    }
    llvm::Value *pointer = load->getPointerOperand()->stripPointerCasts();
    llvm::StoreInst *uniqueStore = nullptr;
    for (llvm::Instruction &inst : *block) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr ||
          store->getPointerOperand()->stripPointerCasts() != pointer ||
          !store->comesBefore(load)) {
        continue;
      }
      if (uniqueStore != nullptr) {
        return nullptr;
      }
      uniqueStore = store;
    }
    if (uniqueStore == nullptr) {
      return nullptr;
    }
    value = stripValueCasts(uniqueStore->getValueOperand());
  }
  return value;
}

// reg_save_area 的 i64 值必须是 ptrtoint(frame + SaveAreaOffset)，允许经过
// 同块一次临时寄存器 store/load 中转（lift 里常见 store @RAX; load @RAX）。
// 只要同块同指针出现第二个候选 store 就保守放弃，不做内存数据流推断。
bool matchesLocalAddressInteger(llvm::Value *value, llvm::BasicBlock *block,
                                const SysVSlotResolver &resolver,
                                const LocalStackSlot &expected) {
  llvm::Value *unwrapped = unwrapSameBlockUniqueRegisterCopy(value, block);
  if (unwrapped == nullptr) {
    return false;
  }
  std::optional<LocalStackSlot> slot = resolver.SlotForAddressInt(unwrapped);
  return slot.has_value() && *slot == expected;
}

struct IntegerOnlyPrologueMatch {
  uint64_t FixedGp = 0;
  LocalStackSlot SaveAreaSlot;
  std::vector<VaListWindow> Windows;
};

// 纯整型 SysV va_start 序言（GCC 在 cfun->va_list_fpr_size == 0 时省略
// XMM 保存区、AL 守卫和死的 fp_offset=48 写）的精确三元组匹配：
//   gp_offset          = store i32 8*k    到 frame + vaOff
//   overflow_arg_area  = store i64 EntrySP+8*m 到 frame + vaOff + 8
//   reg_save_area      = store i64 local_save_area 到 frame + vaOff + 16
// 同一基本块、同一 24 字节槽内必须恰好只有这 3 条 store，且 GP 保存槽连续覆盖
// [k..5]。任何一项不完整都整体放弃（返回 false），绝不半匹配。
// post-frame 与 pre-frame 共用本核心；post 路径要求 overflow 精确为 EntrySP+8
// 且至少 2 个 GP 保存槽（与既有行为完全一致），pre-frame 允许固定的前导栈参
// 偏移 EntrySP+8*m（m>=1）及仅剩 R9 一个 GP 保存槽。
bool matchIntegerOnlyPrologueCore(
    const SysVSlotResolver &resolver, const std::vector<SaveStore> &gpSaves,
    const std::vector<I32Store> &i32Stores, size_t minGpSaves,
    IntegerOnlyPrologueMatch *out) {
  if (gpSaves.size() < minGpSaves) {
    return false;
  }
  const int firstIdx = gpSaves.front().Index;
  if (firstIdx < 0 || firstIdx > 5 || gpSaves.back().Index != 5) {
    return false;
  }
  for (size_t index = 0; index < gpSaves.size(); ++index) {
    if (gpSaves[index].Index != firstIdx + static_cast<int>(index)) {
      return false;
    }
  }
  const std::optional<int64_t> saveAreaOffset = checkedOffsetSub(
      gpSaves.front().Slot.Offset, static_cast<int64_t>(8 * firstIdx));
  if (!saveAreaOffset) {
    return false;
  }
  const llvm::Value *saveAreaBase = gpSaves.front().Slot.Base;
  for (const SaveStore &save : gpSaves) {
    const std::optional<int64_t> expectedOffset = checkedOffsetAdd(
        *saveAreaOffset, static_cast<int64_t>(8 * save.Index));
    if (save.Slot.Base != saveAreaBase || !expectedOffset ||
        save.Slot.Offset != *expectedOffset) {
      return false;
    }
  }
  const uint64_t gpOffsetValue = static_cast<uint64_t>(8 * firstIdx);
  IntegerOnlyPrologueMatch localResult;
  std::set<std::pair<llvm::BasicBlock *, int64_t>> seenWindows;
  for (const I32Store &gp : i32Stores) {
    if (gp.Value != gpOffsetValue || gp.Store == nullptr ||
        gp.Store->getParent() == nullptr || gp.Slot.Base != saveAreaBase) {
      continue;
    }
    const std::optional<int64_t> windowEnd =
        checkedOffsetAdd(gp.Slot.Offset, static_cast<int64_t>(VaListSize));
    const std::optional<int64_t> overflowSlotOffset =
        checkedOffsetAdd(gp.Slot.Offset, 8);
    const std::optional<int64_t> regSaveSlotOffset =
        checkedOffsetAdd(gp.Slot.Offset, 16);
    if (!windowEnd || !overflowSlotOffset || !regSaveSlotOffset) {
      continue;
    }
    llvm::BasicBlock *block = gp.Store->getParent();
    std::vector<llvm::StoreInst *> fieldStores;
    for (llvm::Instruction &inst : *block) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      std::optional<LocalStackSlot> slot =
          resolver.SlotForPointer(store->getPointerOperand());
      if (!slot || slot->Base != gp.Slot.Base ||
          slot->Offset < gp.Slot.Offset ||
          slot->Offset >= *windowEnd) {
        continue;
      }
      fieldStores.push_back(store);
    }
    if (fieldStores.size() != 3) {
      continue;
    }
    llvm::StoreInst *overflowStore = nullptr;
    llvm::StoreInst *regSaveStore = nullptr;
    bool unexpected = false;
    for (llvm::StoreInst *store : fieldStores) {
      std::optional<LocalStackSlot> slot =
          resolver.SlotForPointer(store->getPointerOperand());
      if (!slot) {
        unexpected = true;
        break;
      }
      const int64_t offset = slot->Offset;
      if (offset == gp.Slot.Offset) {
        if (store != gp.Store) {
          unexpected = true;
          break;
        }
        continue;
      }
      if (offset == *overflowSlotOffset &&
          store->getValueOperand()->getType()->isIntegerTy(64)) {
        overflowStore = store;
        continue;
      }
      if (offset == *regSaveSlotOffset &&
          store->getValueOperand()->getType()->isIntegerTy(64)) {
        regSaveStore = store;
        continue;
      }
      unexpected = true;
      break;
    }
    if (unexpected || overflowStore == nullptr || regSaveStore == nullptr) {
      continue;
    }
    if (!matchesLocalAddressInteger(
            regSaveStore->getValueOperand(), block, resolver,
            LocalStackSlot{saveAreaBase, *saveAreaOffset})) {
      continue;
    }
    llvm::Value *overflowValue =
        unwrapSameBlockUniqueRegisterCopy(overflowStore->getValueOperand(),
                                          block);
    if (overflowValue == nullptr || !resolver.IsEntryStackArgumentArea ||
        !resolver.IsEntryStackArgumentArea(overflowValue)) {
      continue;
    }
    if (!seenWindows.insert({block, gp.Slot.Offset}).second) {
      continue;
    }
    if (out != nullptr) {
      VaListWindow window;
      window.Block = block;
      window.GpOffset = static_cast<uint64_t>(gp.Slot.Offset);
      window.IntegerOnly = true;
      window.GpStores.push_back(gp.Store);
      window.FieldStores = {gp.Store, overflowStore, regSaveStore};
      localResult.Windows.push_back(std::move(window));
    }
  }
  if (localResult.Windows.empty() && out != nullptr) {
    return false;
  }
  if (seenWindows.empty()) {
    return false;
  }
  localResult.FixedGp = static_cast<uint64_t>(firstIdx);
  localResult.SaveAreaSlot = LocalStackSlot{saveAreaBase, *saveAreaOffset};
  if (out != nullptr) {
    *out = std::move(localResult);
  }
  return true;
}

bool matchIntegerOnlyPrologue(const SysVSlotResolver &resolver,
                              FunctionPlan &plan,
                              const std::vector<I32Store> &i32Stores,
                              uint64_t &fixedGp,
                              std::vector<VaListWindow> &windows) {
  if (plan.Frame.Base == nullptr || plan.GpSaves.size() < 2) {
    return false;
  }
  IntegerOnlyPrologueMatch match;
  if (!matchIntegerOnlyPrologueCore(resolver, plan.GpSaves, i32Stores, 2,
                                    &match)) {
    return false;
  }
  fixedGp = match.FixedGp;
  windows = std::move(match.Windows);
  return true;
}


// 保存区候选按 (帧, base) 分组。GP 保存寄存器 k 落在 base+8k，XMM 寄存器 k
// 落在 base+48+16k（LowerVASTART 的布局）；同一组内下标重复说明混进了普通
// spill，整组丢弃。GP 组允许只有一个槽（fixed_gp=5），XMM 组至少两个槽才作为
// 候选（单个无关 ZMM spill 很常见）。
struct SaveAreaGroup {
  LocalStackSlot SaveArea;
  std::vector<SaveStore> Saves;
};

bool hasUniqueSaveIndices(const std::vector<SaveStore> &saves) {
  std::set<int> indices;
  for (const SaveStore &save : saves) {
    if (!indices.insert(save.Index).second) {
      return false;
    }
  }
  return true;
}

std::string registerGlobalName(const llvm::Value *value) {
  const auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
      value->stripPointerCasts());
  if (global == nullptr) {
    return std::string();
  }
  if (llvm::MDNode *node = global->getMetadata("notdec.register")) {
    for (const llvm::MDOperand &operand : node->operands()) {
      auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
      if (text != nullptr && text->getString().starts_with("name=")) {
        llvm::StringRef name = text->getString().drop_front(5);
        if (!name.empty()) {
          return name.str();
        }
      }
    }
  }
  return global->getName().str();
}

int xmmRegisterIndex(llvm::StringRef name) {
  llvm::StringRef suffix;
  if (name.starts_with("ZMM")) {
    suffix = name.drop_front(3);
  } else if (name.starts_with("XMM")) {
    suffix = name.drop_front(3);
  } else {
    return -1;
  }
  if (suffix.empty() ||
      suffix.find_first_not_of("0123456789") != llvm::StringRef::npos) {
    return -1;
  }
  unsigned index = 0;
  if (suffix.getAsInteger(10, index) || index > 15) {
    return -1;
  }
  return static_cast<int>(index);
}

std::vector<SaveAreaGroup> collectGpSaveGroups(llvm::Function &function,
                                               const SysVSlotResolver &resolver,
                                               bool preFrame) {
  std::map<LocalStackSlot, std::vector<SaveStore>> groups;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr ||
        !store->getValueOperand()->getType()->isIntegerTy(64)) {
      continue;
    }
    auto *load = llvm::dyn_cast<llvm::LoadInst>(
        stripValueCasts(store->getValueOperand()));
    if (load == nullptr || !load->hasOneUse()) {
      continue;
    }
    const std::string registerName =
        registerGlobalName(load->getPointerOperand());
    if (registerName.empty() ||
        (!preFrame && !isRegisterGlobal(load->getPointerOperand()))) {
      continue;
    }
    int index = gpArgIndex(registerName);
    if (index < 0) {
      continue;
    }
    std::optional<LocalStackSlot> slot =
        resolver.SlotForPointer(store->getPointerOperand());
    if (!slot) {
      continue;
    }
    const std::optional<int64_t> base =
        checkedOffsetSub(slot->Offset, static_cast<int64_t>(8 * index));
    if (!base || (!preFrame && *base < 0)) {
      continue;
    }
    groups[LocalStackSlot{slot->Base, *base}].push_back(
        SaveStore{index, *slot, store, load});
  }
  std::vector<SaveAreaGroup> result;
  for (auto &[key, saves] : groups) {
    if (!preFrame && !hasUniqueSaveIndices(saves)) {
      continue;
    }
    result.push_back(SaveAreaGroup{key, std::move(saves)});
  }
  return result;
}

std::vector<SaveAreaGroup> collectXmmSaveGroups(llvm::Function &function,
                                                const SysVSlotResolver &resolver,
                                                bool preFrame) {
  if (preFrame) {
    std::map<LocalStackSlot, std::set<int>> groups;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      llvm::Value *value = stripValueCasts(store->getValueOperand());
      int index = -1;
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
        if (!isRegisterGlobal(load->getPointerOperand())) {
          continue;
        }
        index = xmmRegisterIndex(registerGlobalName(load->getPointerOperand()));
      } else if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
        std::optional<NativeRegisterPartialReadInfo> read =
            parseNativeRegisterPartialRead(*call);
        if (!read || read->Global == nullptr) {
          continue;
        }
        index = xmmRegisterIndex(registerGlobalName(read->Global));
      } else {
        continue;
      }
      if (index < 0) {
        continue;
      }
      std::optional<LocalStackSlot> slot =
          resolver.SlotForPointer(store->getPointerOperand());
      if (!slot) {
        continue;
      }
      const std::optional<int64_t> base =
          checkedOffsetSub(slot->Offset, static_cast<int64_t>(16 * index));
      if (!base || *base >= 0) {
        continue;
      }
      groups[LocalStackSlot{slot->Base, *base}].insert(index);
    }
    std::vector<SaveAreaGroup> result;
    for (auto &[key, indices] : groups) {
      SaveAreaGroup group;
      group.SaveArea = key;
      for (int index : indices) {
        const std::optional<int64_t> slotOffset =
            checkedOffsetAdd(key.Offset, static_cast<int64_t>(16 * index));
        if (!slotOffset) {
          group.Saves.clear();
          break;
        }
        group.Saves.push_back(
            SaveStore{index, LocalStackSlot{key.Base, *slotOffset}, nullptr,
                      nullptr});
      }
      if (group.Saves.empty()) {
        continue;
      }
      result.push_back(std::move(group));
    }
    return result;
  }
  std::map<LocalStackSlot, std::vector<SaveStore>> groups;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    auto *read = llvm::dyn_cast<llvm::CallBase>(
        stripValueCasts(store->getValueOperand()));
    if (read == nullptr || !read->hasOneUse()) {
      continue;
    }
    std::optional<NativeRegisterPartialReadInfo> partial =
        parseNativeRegisterPartialRead(*read);
    if (!partial || partial->Global == nullptr || partial->ReadWidth != 128) {
      continue;
    }
    int index = floatArgIndex(partial->Global->getName());
    if (index < 0) {
      continue;
    }
    std::optional<LocalStackSlot> slot =
        resolver.SlotForPointer(store->getPointerOperand());
    if (!slot) {
      continue;
    }
    int64_t fieldOffset =
        static_cast<int64_t>(GpSaveAreaSize + 16 * static_cast<uint64_t>(index));
    if (slot->Offset < fieldOffset) {
      continue;
    }
    int64_t base = slot->Offset - fieldOffset;
    groups[LocalStackSlot{slot->Base, base}].push_back(
        SaveStore{index, *slot, store, read});
  }
  std::vector<SaveAreaGroup> result;
  for (auto &[key, saves] : groups) {
    if (saves.size() < 2 || !hasUniqueSaveIndices(saves)) {
      continue;
    }
    result.push_back(SaveAreaGroup{key, std::move(saves)});
  }
  return result;
}

std::vector<I32Store> collectConstantI32Stores(llvm::Function &function,
                                               const SysVSlotResolver &resolver) {
  std::vector<I32Store> stores;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr ||
        !store->getValueOperand()->getType()->isIntegerTy(32)) {
      continue;
    }
    auto *constant =
        llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    if (constant == nullptr) {
      continue;
    }
    std::optional<LocalStackSlot> slot =
        resolver.SlotForPointer(store->getPointerOperand());
    if (!slot) {
      continue;
    }
    stores.push_back(I32Store{*slot, constant->getZExtValue(), store});
  }
  return stores;
}

// Clang 22 -O2 的 SysV va_start 会把 gp_offset/fp_offset 两个 i32 字段合并成
// 一条 8 字节常量 store（movabs $0x3000000010, %rax; mov %rax, (%rsp) 形态，
// 即后端对相邻字段 store 的合并）：低 32 位是 gp_offset=8k，高 32 位是
// fp_offset=48。只认这种精确打包形态，与分离的 i32 对等价；其余 i64 常量
// store 不猜。
struct PackedGpFpStore {
  LocalStackSlot Slot;
  uint64_t GpValue = 0;
  llvm::Instruction *Store = nullptr;
};

std::vector<PackedGpFpStore>
collectPackedGpFpStores(llvm::Function &function,
                        const SysVSlotResolver &resolver, bool preFrame) {
  std::vector<PackedGpFpStore> stores;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr || store->isVolatile() || store->isAtomic() ||
        !store->getValueOperand()->getType()->isIntegerTy(64)) {
      continue;
    }
    auto *constant =
        llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    if (constant == nullptr) {
      continue;
    }
    const uint64_t raw = constant->getZExtValue();
    const uint64_t gpValue = raw & 0xffffffffULL;
    const uint64_t fpValue = raw >> 32;
    if (preFrame) {
      if (gpValue > GpSaveAreaSize || gpValue % 8 != 0 ||
          fpValue < FpOffsetBase || (fpValue - FpOffsetBase) % 16 != 0) {
        continue;
      }
    } else {
      if (fpValue != FpOffsetBase || gpValue % 8 != 0 ||
          gpValue > GpSaveAreaSize) {
        continue;
      }
    }
    std::optional<LocalStackSlot> slot =
        resolver.SlotForPointer(store->getPointerOperand());
    if (!slot) {
      continue;
    }
    stores.push_back(PackedGpFpStore{*slot, gpValue, store});
  }
  return stores;
}

bool isPeeledGpSaveLoadType(llvm::Type *type) {
  if (type->isPointerTy()) {
    return true;
  }
  auto *integer = llvm::dyn_cast<llvm::IntegerType>(type);
  return integer != nullptr && integer->getBitWidth() <= 64;
}

std::vector<llvm::LoadInst *>
directLoadsFromFrameSlot(llvm::Function &function,
                         const SysVSlotResolver &resolver,
                         const LocalStackSlot &frame, int64_t offset) {
  std::vector<llvm::LoadInst *> loads;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    std::optional<LocalStackSlot> slot =
        resolver.SlotForPointer(load->getPointerOperand());
    if (slot && slot->Base == frame.Base && slot->Offset == offset) {
      loads.push_back(load);
    }
  }
  return loads;
}

// GCC -O3 会把开头几个 GP 变参 va_arg 剥离成直接读保存区：
//   va_start 块先读 base+8*firstIdx，并把 gp_offset 写成 8*(firstIdx+1)；
//   后续每一步在自己的单前驱块里读 base+8*k，并写 gp_offset=8*(k+1)。
// 只有严格完整、且保存区里的所有直接读都归入这条链时才认；否则返回
// std::nullopt 让整个候选放弃。false 表示不满足剥离形态的前置条件，按普通
// 序言继续校验。
std::optional<bool> tryMatchPeeledGpVaArgs(FunctionPlan &plan,
                                           const SysVSlotResolver &resolver) {
  if (plan.VaListWindows.size() != 1 || plan.GpSaves.empty()) {
    return false;
  }
  VaListWindow &window = plan.VaListWindows.front();
  if (window.IntegerOnly || window.Block == nullptr) {
    return false;
  }

  std::vector<SaveStore> saves = plan.GpSaves;
  std::sort(saves.begin(), saves.end(),
            [](const SaveStore &lhs, const SaveStore &rhs) {
              return lhs.Index < rhs.Index;
            });
  const int firstIdx = saves.front().Index;
  if (firstIdx < 0 || firstIdx > 4) {
    return false;
  }
  if (saves.size() != static_cast<size_t>(6 - firstIdx)) {
    return false;
  }
  for (size_t index = 0; index < saves.size(); ++index) {
    if (saves[index].Index != firstIdx + static_cast<int>(index)) {
      return false;
    }
  }
  if (plan.Info.FixedGp != static_cast<uint64_t>(firstIdx + 1)) {
    return false;
  }
  if (plan.Info.SaveAreaOffset >
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return std::nullopt;
  }
  const int64_t saveAreaBase =
      static_cast<int64_t>(plan.Info.SaveAreaOffset);
  auto saveAreaSlotOffset = [&](int index) {
    return checkedOffsetAdd(saveAreaBase,
                            static_cast<int64_t>(8 * index));
  };
  const std::optional<int64_t> saveAreaEnd =
      checkedOffsetAdd(saveAreaBase, static_cast<int64_t>(GpSaveAreaSize));
  if (!saveAreaEnd) {
    return std::nullopt;
  }
  for (const SaveStore &save : saves) {
    const std::optional<int64_t> expectedOffset =
        saveAreaSlotOffset(save.Index);
    if (save.Slot.Base != plan.Frame.Base || !expectedOffset ||
        save.Slot.Offset != *expectedOffset) {
      return false;
    }
  }

  const std::optional<int64_t> step0Offset = saveAreaSlotOffset(firstIdx);
  if (!step0Offset) {
    return std::nullopt;
  }
  llvm::LoadInst *step0 = nullptr;
  for (llvm::LoadInst *load :
       directLoadsFromFrameSlot(*plan.Function, resolver, plan.Frame,
                                *step0Offset)) {
    if (load->getParent() != window.Block) {
      continue;
    }
    if (step0 != nullptr) {
      return std::nullopt;
    }
    step0 = load;
  }
  if (step0 == nullptr || !isPeeledGpSaveLoadType(step0->getType())) {
    return std::nullopt;
  }

  std::vector<PeeledGpStep> steps;
  steps.push_back(PeeledGpStep{step0, nullptr});
  llvm::BasicBlock *previousBlock = window.Block;
  for (int index = firstIdx + 1; index <= 5; ++index) {
    const std::optional<int64_t> offset = saveAreaSlotOffset(index);
    if (!offset) {
      return std::nullopt;
    }
    std::vector<llvm::LoadInst *> loads =
        directLoadsFromFrameSlot(*plan.Function, resolver, plan.Frame, *offset);
    if (loads.empty()) {
      break;
    }
    if (loads.size() != 1) {
      return std::nullopt;
    }
    llvm::LoadInst *load = loads.front();
    if (!isPeeledGpSaveLoadType(load->getType()) ||
        load->getParent() == nullptr) {
      return std::nullopt;
    }
    if (load->getParent()->getSinglePredecessor() != previousBlock) {
      return std::nullopt;
    }
    llvm::StoreInst *bumpStore = nullptr;
    for (llvm::Instruction &inst : *load->getParent()) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr ||
          !store->getValueOperand()->getType()->isIntegerTy(32)) {
        continue;
      }
      auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
      if (constant == nullptr ||
          constant->getZExtValue() !=
              static_cast<uint64_t>(8 * (index + 1))) {
        continue;
      }
      std::optional<LocalStackSlot> slot =
          resolver.SlotForPointer(store->getPointerOperand());
      if (!slot || slot->Base != plan.Frame.Base ||
          slot->Offset != static_cast<int64_t>(window.GpOffset)) {
        continue;
      }
      bumpStore = store;
      break;
    }
    if (bumpStore == nullptr) {
      return std::nullopt;
    }
    steps.push_back(PeeledGpStep{load, bumpStore});
    previousBlock = load->getParent();
  }

  // 完整性护栏：保存区里的每一条直接 load 都必须归入上面的剥离步骤。只要
  // 有一条对不上就整体放弃，绝不留下半改的读。
  std::set<llvm::LoadInst *> matchedLoads;
  for (const PeeledGpStep &step : steps) {
    matchedLoads.insert(step.Load);
  }
  for (llvm::Instruction &inst : llvm::instructions(*plan.Function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    std::optional<LocalStackSlot> slot =
        resolver.SlotForPointer(load->getPointerOperand());
    if (!slot || slot->Base != plan.Frame.Base ||
        slot->Offset < saveAreaBase || slot->Offset >= *saveAreaEnd) {
      continue;
    }
    if (matchedLoads.count(load) == 0) {
      return std::nullopt;
    }
  }

  plan.Info.FixedGp = static_cast<uint64_t>(firstIdx);
  plan.PeeledStep0Load = step0;
  plan.PeeledGpSteps = std::move(steps);
  return true;
}

std::optional<FunctionPlan>
validateSaveAreaCandidate(llvm::Function &function,
                          const SysVSlotResolver &resolver,
                          const std::vector<I32Store> &allI32Stores,
                          const std::vector<PackedGpFpStore> &packedStores,
                          const LocalStackSlot &saveAreaSlot,
                          const std::vector<SaveStore> &gpSaves) {
  if (saveAreaSlot.Base == nullptr || saveAreaSlot.Offset < 0) {
    return std::nullopt;
  }
  FunctionPlan plan;
  plan.Function = &function;
  plan.Frame = LocalStackSlot{saveAreaSlot.Base, 0};
  const std::optional<int64_t> gpSaveEnd = checkedOffsetAdd(
      saveAreaSlot.Offset, static_cast<int64_t>(GpSaveAreaSize));
  if (!gpSaveEnd) {
    return std::nullopt;
  }
  plan.Info.SaveAreaOffset = static_cast<uint64_t>(saveAreaSlot.Offset);
  plan.GpSaves = gpSaves;
  std::string saved;
  for (const SaveStore &save : plan.GpSaves) {
    if (!saved.empty()) {
      saved += ",";
    }
    saved += GpArgOrder[save.Index].str();
  }
  plan.Info.SavedRegisters = saved;

  // 1) va_list 初始化：同一帧上相邻 4 字节的 i32 对（gp_offset=8k, fp_offset=48）。
  std::vector<I32Store> i32Stores;
  for (const I32Store &store : allI32Stores) {
    if (store.Slot.Base == plan.Frame.Base) {
      i32Stores.push_back(store);
    }
  }
  std::optional<uint64_t> fixedGp;
  std::vector<VaListWindow> vaListWindows;
  for (const I32Store &fp : i32Stores) {
    if (fp.Value != FpOffsetBase) {
      continue;
    }
    for (const I32Store &gp : i32Stores) {
      // va_start 的四个字段 store 由后端在同一基本块里展开；跨基本块看到的
      // gp_offset 写更可能是后续 va_arg 的常量折叠（例如 store i32 24 推进
      // gp_offset），把它和入口块的 fp_offset=48 配成一对会得到另一个
      // fixed_gp，触发下面的冲突检查而放弃整个函数。只接受同块配对；同块内
      // 仍出现多个不同 gp_offset 时，下面的 fixedGp 冲突检查继续保守拒绝。
      if (gp.Store->getParent() == nullptr ||
          gp.Store->getParent() != fp.Store->getParent()) {
        continue;
      }
      const std::optional<int64_t> fpSlotOffset =
          checkedOffsetAdd(gp.Slot.Offset, static_cast<int64_t>(4));
      if (gp.Value % 8 != 0 || gp.Value > GpSaveAreaSize ||
          !fpSlotOffset || fpSlotOffset != fp.Slot.Offset ||
          gp.Slot.Base != fp.Slot.Base) {
        continue;
      }
      uint64_t candidate = gp.Value / 8;
      if (fixedGp.has_value() && *fixedGp != candidate) {
        // gp_offset/fp_offset 是函数级常量：后端按签名里的固定参数个数算
        // （X86ISelLoweringCall.cpp:1561-1562），同一个函数的每个真 va_start 写的
        // 都一样。对不上说明其中一对常量不是 va_start 序列，保守跳过。
        return std::nullopt;
      }
      fixedGp = candidate;
      VaListWindow *window = nullptr;
      for (VaListWindow &existing : vaListWindows) {
        if (existing.Block == gp.Store->getParent() &&
            existing.GpOffset == static_cast<uint64_t>(gp.Slot.Offset)) {
          window = &existing;
          break;
        }
      }
      if (window == nullptr) {
        vaListWindows.push_back(VaListWindow{
            gp.Store->getParent(), static_cast<uint64_t>(gp.Slot.Offset), {},
            {}});
        window = &vaListWindows.back();
      }
      // 外层 fp、内层 gp 是笛卡尔积，同一个 gp store 会被同槽的多个 fp store
      // 重复匹配（同块两次初始化时），按指令去重，保证一个站点点数一次。
      bool knownStore = false;
      for (llvm::Instruction *existingStore : window->GpStores) {
        if (existingStore == gp.Store) {
          knownStore = true;
          break;
        }
      }
      if (!knownStore) {
        window->GpStores.push_back(gp.Store);
      }
    }
  }
  // 打包 i64 形态（Clang 22 movabs 合并 store）：一条 store 同时给出
  // gp_offset 与 fp_offset=48，窗口语义与上面的 i32 对完全一致。同槽同块
  // 混用两种形态说明不是编译器生成的单一 va_start 序列，保守放弃整个候选；
  // fixed_gp 与已有窗口冲突时同样放弃（与 i32 对的冲突判据一致）。
  for (const PackedGpFpStore &packed : packedStores) {
    if (packed.Slot.Base != plan.Frame.Base ||
        packed.Store->getParent() == nullptr) {
      continue;
    }
    const uint64_t candidate = packed.GpValue / 8;
    if (fixedGp.has_value() && *fixedGp != candidate) {
      return std::nullopt;
    }
    fixedGp = candidate;
    VaListWindow *window = nullptr;
    for (VaListWindow &existing : vaListWindows) {
      if (existing.Block == packed.Store->getParent() &&
          existing.GpOffset == static_cast<uint64_t>(packed.Slot.Offset)) {
        window = &existing;
        break;
      }
    }
    if (window == nullptr) {
      vaListWindows.push_back(VaListWindow{
          packed.Store->getParent(),
          static_cast<uint64_t>(packed.Slot.Offset), {}, {}});
      window = &vaListWindows.back();
    } else {
      for (llvm::Instruction *existingStore : window->GpStores) {
        auto *existingI32 = llvm::dyn_cast<llvm::StoreInst>(existingStore);
        if (existingI32 != nullptr &&
            existingI32->getValueOperand()->getType()->isIntegerTy(32)) {
          return std::nullopt;
        }
      }
    }
    bool knownStore = false;
    for (llvm::Instruction *existingStore : window->GpStores) {
      if (existingStore == packed.Store) {
        knownStore = true;
        break;
      }
    }
    if (!knownStore) {
      window->GpStores.push_back(packed.Store);
    }
  }
  // 主路径（fp_offset=48 + XMM 保存区 + AL 守卫）没有任何窗口时，才尝试
  // GCC 纯整型序言：它没有 fp_offset，也没有 AL 测试，只能靠精确三元组 + 连续
  // GP 保存槽确认。主路径命中时这里完全不介入，行为保持不变。
  bool integerOnlyPrologue = false;
  if (!fixedGp.has_value()) {
    if (!vaListWindows.empty()) {
      return std::nullopt;
    }
    uint64_t integerOnlyFixedGp = 0;
    if (!matchIntegerOnlyPrologue(resolver, plan, i32Stores,
                                  integerOnlyFixedGp, vaListWindows)) {
      return std::nullopt;
    }
    fixedGp = integerOnlyFixedGp;
    integerOnlyPrologue = true;
  }
  plan.Info.FixedGp = *fixedGp;
  // metadata / 诊断只记第一个初始化点的槽（va_list= 目前没有别的消费者）。
  plan.Info.VaListOffset = vaListWindows.front().GpOffset;
  plan.VaListWindows = std::move(vaListWindows);
  // GCC -O3 可能把入口几个 GP va_arg 剥离成对保存区的直接读，并把窗口的
  // gp_offset 推进到剥离后的值。严格识别这条链；识别失败整体放弃候选。
  if (!integerOnlyPrologue) {
    std::optional<bool> peeled = tryMatchPeeledGpVaArgs(plan, resolver);
    if (!peeled.has_value()) {
      return std::nullopt;
    }
  }
  // 只保存了 1 个 GP 槽：只有"变参 GP 寄存器只剩 R9 一个"（fixed_gp=5）时才
  // 成立 —— 此时保存区本来就只有一个槽，编译器生成的序言就是这么写的
  // （lighttpd 的 log_pri(errh,msg,pri,int,fmt,...) 变参全在 R9）。旧实现要求
  // 保存区至少 2 个槽，把这类函数漏成"6 个固定参数"：它保存区里对 R9 的读被
  // 当成固定形参 R9，于是所有调用点都要凑一个 R9（凑不出就退化成一串
  // call_effect_mixed 占位）。保存区布局仍然由 va_list 的 gp_offset、FP 区的
  // 16 字节对齐窗口和守 XMM 保存的 AL 测试共同印证，见下方步骤。
  if (plan.GpSaves.size() == 1 && plan.Info.FixedGp != 5) {
    return std::nullopt;
  }
  // 零 GP 槽同理：只有"6 个 GP 参数寄存器全是固定参数"（fixed_gp=6）时，编译器
  // 才会一个 GP 变参寄存器都不保存。gp_offset 对不上说明前面那段自洽的 XMM 组
  // 不是变参保存区。
  if (plan.GpSaves.empty()) {
    if (plan.Info.FixedGp != 6) {
      return std::nullopt;
    }
    // 既然一个 GP 变参寄存器都没保存，编译器不会写 [base, base+48)。有 store
    // 说明这组自洽的 XMM 候选不是真正的变参保存区。
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      std::optional<LocalStackSlot> slot =
          resolver.SlotForPointer(store->getPointerOperand());
      if (slot && slot->Base == plan.Frame.Base &&
          slot->Offset >= static_cast<int64_t>(plan.Info.SaveAreaOffset) &&
          slot->Offset < *gpSaveEnd) {
        return std::nullopt;
      }
    }
  }
  // 保存的寄存器必须都是变参寄存器（固定参数的槽不该出现在保存区里；
  // -O0 那种保存全部 6 个的形态本轮保守跳过）。
  for (const SaveStore &save : plan.GpSaves) {
    if (static_cast<uint64_t>(save.Index) < plan.Info.FixedGp) {
      return std::nullopt;
    }
  }

  // 4) FP 保存区：区间内每个 store 都必须是可删的 XMM 保存（否则放弃改写，
  //    避免留下读 ZMM 的入口值）。先算它：AL 测试的判定要用"XMM 保存块"。
  int64_t fpBase = *gpSaveEnd;
  const std::optional<int64_t> fpSaveEnd =
      checkedOffsetAdd(fpBase, static_cast<int64_t>(FpSaveAreaSize));
  if (!fpSaveEnd) {
    return std::nullopt;
  }
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    std::optional<LocalStackSlot> slot =
        resolver.SlotForPointer(store->getPointerOperand());
    if (!slot || slot->Base != plan.Frame.Base || slot->Offset < fpBase ||
        slot->Offset >= *fpSaveEnd) {
      continue;
    }
    auto *read = llvm::dyn_cast<llvm::CallBase>(
        stripValueCasts(store->getValueOperand()));
    std::optional<NativeRegisterPartialReadInfo> partial =
        read == nullptr ? std::nullopt
                        : parseNativeRegisterPartialRead(*read);
    if (integerOnlyPrologue) {
      // 纯整型序言根本没有 FP 保存区；这段偏移区间可能被 callee-saved spill
      // 等无关 store 复用。只有真正像 XMM 保存的 store 才继续走原校验；其余
      //（例如 R15 spill）一律忽略。发现任何 XMM 保存时仍要求 AL 测试。
      bool looksLikeXmmSave =
          partial.has_value() && partial->Global != nullptr &&
          partial->ReadWidth == 128 &&
          floatArgIndex(partial->Global->getName()) >= 0;
      if (!looksLikeXmmSave) {
        continue;
      }
    }
    if (!partial || partial->Global == nullptr || partial->ReadWidth != 128) {
      return std::nullopt;
    }
    int index = floatArgIndex(partial->Global->getName());
    if (index < 0 || !store->getValueOperand()->hasOneUse()) {
      return std::nullopt;
    }
    if (slot->Offset != fpBase + 16 * static_cast<int64_t>(index)) {
      return std::nullopt;
    }
    plan.XmmSaves.push_back(SaveStore{index, *slot, store, read});
  }
  // 单个 GP 保存槽的证据偏薄：再要求 FP 区至少 2 个 XMM 保存槽。真实序言里
  // clang 一次保存 8 个 XMM，2 个的下限不会漏掉正常形态。
  if (plan.GpSaves.size() == 1 && plan.XmmSaves.size() < 2) {
    return std::nullopt;
  }
  std::set<llvm::BasicBlock *> xmmSaveBlocks;
  for (const SaveStore &save : plan.XmmSaves) {
    if (save.Store != nullptr && save.Store->getParent() != nullptr) {
      xmmSaveBlocks.insert(save.Store->getParent());
    }
  }

  // 3) AL 测试（编译器 test al,al，决定是否保存 XMM）。函数里往往还有很多别的 AL
  //    用途 —— 格式解析的 cmp al,k、把 AL 当数据搬进别的寄存器……旧实现把这些
  //    都当 AL 测试根，一旦闭包碰到非标志用途就整函数放弃（hi_sdscatfmt 有 92 个
  //    cmp al,k，整个变参函数因此漏掉）。
  //    只挑"守着 XMM 保存区"的那条链：从 partial_read.i64.i8(@RAX) 出发做**标志
  //    用途**的传递闭包（碰到别的用途只停在那条边上，不影响这条链），链经过的块
  //    里若有一个条件分支直接跳到含 XMM 保存 store 的块，这条链才算数。一条都
  //    没有才放弃改写。
  //    纯整型序言（integerOnlyPrologue 且没有 XMM 保存）不生成 test al,al：
  //    编译器没有要守的 XMM 保存区，AL 只是别的数据用途，整段跳过。
  if (!integerOnlyPrologue || !plan.XmmSaves.empty()) {
    std::vector<llvm::Instruction *> alRoots;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (isAlTestRoot(inst)) {
        alRoots.push_back(&inst);
      }
    }
    if (alRoots.empty()) {
      return std::nullopt;
    }
    std::set<llvm::Instruction *> alTest;
    for (llvm::Instruction *root : alRoots) {
      std::set<llvm::Instruction *> closure;
      std::set<llvm::BasicBlock *> touchedBlocks;
      llvm::SmallVector<llvm::Instruction *, 16> worklist{root};
      while (!worklist.empty()) {
        llvm::Instruction *current = worklist.pop_back_val();
        if (!closure.insert(current).second) {
          continue;
        }
        if (current->getParent() != nullptr) {
          touchedBlocks.insert(current->getParent());
        }
        for (llvm::User *user : current->users()) {
          auto *userInst = llvm::dyn_cast<llvm::Instruction>(user);
          if (userInst == nullptr) {
            continue;
          }
          if (auto *store = llvm::dyn_cast<llvm::StoreInst>(userInst)) {
            if (isFlagRegisterGlobal(store->getPointerOperand())) {
              closure.insert(store);
              if (store->getParent() != nullptr) {
                touchedBlocks.insert(store->getParent());
              }
            }
            continue;
          }
          if (llvm::isa<llvm::BinaryOperator>(userInst) ||
              llvm::isa<llvm::ICmpInst>(userInst) ||
              llvm::isa<llvm::CastInst>(userInst)) {
            worklist.push_back(userInst);
            continue;
          }
          if (auto *call = llvm::dyn_cast<llvm::CallBase>(userInst)) {
            // 标志位计算里还会用 llvm.ctpop（PF）这类纯 intrinsic：它们也是
            // AL 测试链的一部分，跟着一起当死代码清理。
            llvm::Function *callee = call->getCalledFunction();
            if (callee != nullptr && callee->isIntrinsic() &&
                !call->mayHaveSideEffects()) {
              worklist.push_back(userInst);
            }
            continue;
          }
          if (llvm::isa<llvm::BranchInst>(userInst) &&
              userInst->getParent() != nullptr) {
            touchedBlocks.insert(userInst->getParent());
          }
        }
      }
      bool guardsXmmSaves = false;
      for (llvm::BasicBlock *block : touchedBlocks) {
        auto *branch = llvm::dyn_cast_or_null<llvm::BranchInst>(
            block == nullptr ? nullptr : block->getTerminator());
        if (branch == nullptr || !branch->isConditional()) {
          continue;
        }
        for (llvm::BasicBlock *successor : branch->successors()) {
          if (xmmSaveBlocks.count(successor) != 0) {
            guardsXmmSaves = true;
          }
        }
      }
      if (guardsXmmSaves) {
        alTest.insert(closure.begin(), closure.end());
      }
    }
    if (alTest.empty()) {
      return std::nullopt;
    }
    plan.AlTestInstructions.assign(alTest.begin(), alTest.end());
  }

  // 5) 每个窗口的字段 store。窗口 = (块, va_list 槽)：编译器 LowerVASTART 的 4 个
  //    字段 store（gp_offset+0、fp_offset+4、overflow_arg_area+8、
  //    reg_save_area+16）全部以同一个 ap 为 base，所以同一段 24 字节槽就是这次
  //    va_start 写的那个 va_list；指针字段允许缺失（值可能经过寄存器中转）。
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    std::optional<LocalStackSlot> slot =
        resolver.SlotForPointer(store->getPointerOperand());
    if (!slot || slot->Base != plan.Frame.Base) {
      continue;
    }
    const uint64_t offset = static_cast<uint64_t>(slot->Offset);
    for (VaListWindow &window : plan.VaListWindows) {
      // 纯整型窗口的 FieldStores 在精确三元组匹配时已经确定，不能再把同块
      // 同槽的其它 store（例如 va_arg 的 gp_offset 推进写）收进来一起删。
      if (window.IntegerOnly) {
        continue;
      }
      if (store->getParent() != window.Block || offset < window.GpOffset ||
          offset >= window.GpOffset + VaListSize) {
        continue;
      }
      window.FieldStores.push_back(store);
      break;
    }
  }

  // 每个窗口至少要凑出 gp_offset 和 fp_offset 两个字段，否则这个窗口只匹配到
  // 一半（例如两个字段被 lift 分到了不同块）——整函数放弃，不半改。
  for (const VaListWindow &window : plan.VaListWindows) {
    if (window.FieldStores.size() < 2) {
      return std::nullopt;
    }
  }
  // 第 2 个及以后的窗口要有独立证据：编译器 LowerVASTART 的四个字段里，gp+16 是
  // reg_save_area 指针（函数级保存区地址，X86ISelLoweringCall.cpp:1563），任何
  // 用到变参的函数都必须写它。为什么只认形态、不比对它等于哪个保存区：这个阶段
  // lift 的指针值还可能经过寄存器中转（store 的值是 load i64, ptr @RAX 这种），
  // 比对就要追寄存器数据流 —— 本 pass 不做通用数据流推断。所以门槛是"gp+16 处有
  // 一个 64 位、非常量的 store"（普通结构体那种 {8k, 48} 常量对挡在这里）。
  // 第一个窗口沿用整函数证据（保存区 + AL 测试 + gp/fp 相邻），不额外收紧，
  // 避免把现在能识别的单点函数挡掉。
  for (size_t index = 1; index < plan.VaListWindows.size(); ++index) {
    const VaListWindow &window = plan.VaListWindows[index];
    bool hasSaveAreaStore = false;
    for (llvm::Instruction *store : window.FieldStores) {
      auto *storeInst = llvm::dyn_cast<llvm::StoreInst>(store);
      std::optional<LocalStackSlot> slot =
          resolver.SlotForPointer(storeInst->getPointerOperand());
      if (!slot || static_cast<uint64_t>(slot->Offset) !=
                       window.GpOffset + 16) {
        continue;
      }
      llvm::Value *value = storeInst->getValueOperand();
      if (!llvm::isa<llvm::Constant>(value) &&
          value->getType()->isIntegerTy(64)) {
        hasSaveAreaStore = true;
        break;
      }
    }
    if (!hasSaveAreaStore) {
      return std::nullopt;
    }
  }

  return plan;
}

// 所有通过完整校验的候选里，保存的寄存器总数最多者胜；平局先看 XMM 槽数，
// 再看更低的 SaveAreaOffset，保证跨平台/跨遍历顺序结果确定。
bool isBetterVarArgPlan(const FunctionPlan &candidate, const FunctionPlan &best) {
  const uint64_t candidateTotal =
      candidate.GpSaves.size() + candidate.XmmSaves.size();
  const uint64_t bestTotal = best.GpSaves.size() + best.XmmSaves.size();
  if (candidateTotal != bestTotal) {
    return candidateTotal > bestTotal;
  }
  if (candidate.XmmSaves.size() != best.XmmSaves.size()) {
    return candidate.XmmSaves.size() > best.XmmSaves.size();
  }
  return candidate.Info.SaveAreaOffset < best.Info.SaveAreaOffset;
}

std::optional<FunctionPlan> analyzeFunction(llvm::Function &function) {
  const SysVSlotResolver resolver = makePostFrameSlotResolver(function);
  const std::vector<I32Store> i32Stores =
      collectConstantI32Stores(function, resolver);
  const std::vector<PackedGpFpStore> packedStores =
      collectPackedGpFpStores(function, resolver, false);

  std::map<LocalStackSlot, SaveAreaGroup> candidates;
  for (SaveAreaGroup &group : collectGpSaveGroups(function, resolver, false)) {
    SaveAreaGroup &candidate = candidates[group.SaveArea];
    candidate.Saves = std::move(group.Saves);
  }
  // XMM 组只负责贡献 (帧, base) 候选；真正的 XMM 保存槽由 FP 区间校验统一
  // 枚举，不直接信任收集阶段的子集。
  for (SaveAreaGroup &group :
       collectXmmSaveGroups(function, resolver, false)) {
    (void)candidates[group.SaveArea];
  }
  if (candidates.empty()) {
    return std::nullopt;
  }

  std::optional<FunctionPlan> best;
  for (auto &[key, group] : candidates) {
    std::optional<FunctionPlan> plan = validateSaveAreaCandidate(
        function, resolver, i32Stores, packedStores, key, group.Saves);
    if (!plan.has_value()) {
      continue;
    }
    if (!best.has_value() || isBetterVarArgPlan(*plan, *best)) {
      best = std::move(plan);
    }
  }
  return best;
}

bool detectPreFrameSysVVarArg(llvm::Function &function,
                              const NativeStackAddressAnalysis &addresses) {
  if (function.isVarArg() ||
      function.getMetadata(VarArgMetadataName) != nullptr) {
    return true;
  }
  SysVSlotResolver resolver;
  auto toLocalSlot =
      [](const std::optional<NativeStackAddress> &address)
      -> std::optional<LocalStackSlot> {
    if (!address) {
      return std::nullopt;
    }
    if (address->Kind == NativeStackAddressKind::EntryStackPointer) {
      if (address->Offset < 0) {
        return LocalStackSlot{nullptr, address->Offset};
      }
      return std::nullopt;
    }
    if (address->Kind == NativeStackAddressKind::NativeFrame) {
      return LocalStackSlot{address->Base, address->Offset};
    }
    return std::nullopt;
  };
  resolver.SlotForPointer = [&](llvm::Value *pointer) {
    return toLocalSlot(addresses.addressForPointer(pointer));
  };
  resolver.SlotForAddressInt =
      [&](llvm::Value *value) -> std::optional<LocalStackSlot> {
    if (std::optional<LocalStackSlot> slot =
            toLocalSlot(addresses.addressForIntegerValue(value))) {
      return slot;
    }
    // ptrtoint(ptr) 经 stripValueCasts 后是本地指针；pre-frame 的
    // NativeStackAddressAnalysis::addressForInteger 对 EntryStackPointer
    // 指针不递归，这里补走 addressForPointer。
    llvm::Value *stripped = stripValueCasts(value);
    if (stripped != nullptr && stripped->getType()->isPointerTy()) {
      return toLocalSlot(addresses.addressForPointer(stripped));
    }
    return std::nullopt;
  };
  resolver.IsEntryStackArgumentArea = [&](llvm::Value *value) {
    auto isStackArgumentAddress = [](const NativeStackAddress *address) {
      return address != nullptr &&
             address->Kind == NativeStackAddressKind::EntryStackPointer &&
             address->Offset >= 8 && address->Offset % 8 == 0;
    };
    std::optional<NativeStackAddress> address =
        addresses.addressForIntegerValue(value);
    if (isStackArgumentAddress(address.has_value() ? &*address : nullptr)) {
      return true;
    }
    llvm::Value *stripped = stripValueCasts(value);
    if (stripped != nullptr && stripped->getType()->isPointerTy()) {
      std::optional<NativeStackAddress> pointerAddress =
          addresses.addressForPointer(stripped);
      return isStackArgumentAddress(pointerAddress.has_value()
                                        ? &*pointerAddress
                                        : nullptr);
    }
    return false;
  };

  bool hasVaStart = false;
  bool hasAlTest = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      const llvm::Function *called = call->getCalledFunction();
      if (called != nullptr &&
          (called->getName().starts_with("llvm.va_start") ||
           (called->isIntrinsic() &&
            called->getIntrinsicID() == llvm::Intrinsic::vastart))) {
        hasVaStart = true;
      }
    }
    if (isAlTestRoot(inst)) {
      hasAlTest = true;
    }
  }
  if (hasVaStart) {
    return true;
  }

  const std::vector<I32Store> i32Stores =
      collectConstantI32Stores(function, resolver);
  const std::vector<PackedGpFpStore> packedStores =
      collectPackedGpFpStores(function, resolver, true);

  bool hasVaListPair = false;
  for (const I32Store &gp : i32Stores) {
    if (gp.Value > GpSaveAreaSize || gp.Value % 8 != 0) {
      continue;
    }
    const std::optional<int64_t> fpSlotOffset =
        checkedOffsetAdd(gp.Slot.Offset, static_cast<int64_t>(4));
    if (!fpSlotOffset) {
      continue;
    }
    for (const I32Store &fp : i32Stores) {
      if (fp.Slot.Base != gp.Slot.Base ||
          fp.Slot.Offset != *fpSlotOffset) {
        continue;
      }
      if (fp.Value >= FpOffsetBase && (fp.Value - FpOffsetBase) % 16 == 0) {
        hasVaListPair = true;
        break;
      }
    }
    if (hasVaListPair) {
      break;
    }
  }
  const bool hasPackedGpFpPair = !packedStores.empty();

  std::vector<SaveAreaGroup> gpGroups =
      collectGpSaveGroups(function, resolver, true);
  bool hasSaveArea = false;
  for (const SaveAreaGroup &group : gpGroups) {
    std::set<int> indices;
    for (const SaveStore &save : group.Saves) {
      indices.insert(save.Index);
    }
    if (indices.size() >= 2) {
      hasSaveArea = true;
      break;
    }
  }

  bool hasXmmSaveArea = false;
  for (const SaveAreaGroup &group :
       collectXmmSaveGroups(function, resolver, true)) {
    std::set<int> indices;
    for (const SaveStore &save : group.Saves) {
      indices.insert(save.Index);
    }
    if (indices.size() >= 4) {
      hasXmmSaveArea = true;
      break;
    }
  }

  // GCC 纯整型三元组：没有 fp_offset / XMM 保存区 / AL 测试，只能靠精确三元组
  // + 连续 GP 保存槽 [k..5] 确认。pre-frame 允许只有 R9 一个保存槽（k=5）。
  for (const SaveAreaGroup &group : gpGroups) {
    if (group.Saves.empty()) {
      continue;
    }
    std::vector<SaveStore> sorted = group.Saves;
    std::sort(sorted.begin(), sorted.end(),
              [](const SaveStore &lhs, const SaveStore &rhs) {
                if (lhs.Index != rhs.Index) {
                  return lhs.Index < rhs.Index;
                }
                return lhs.Slot < rhs.Slot;
              });
    if (matchIntegerOnlyPrologueCore(resolver, sorted, i32Stores, 1,
                                     nullptr)) {
      return true;
    }
  }

  if ((hasVaListPair || hasPackedGpFpPair) &&
      (hasSaveArea || hasXmmSaveArea || hasAlTest)) {
    return true;
  }
  if (hasAlTest && hasXmmSaveArea) {
    return true;
  }
  return false;
}

void eraseIfDead(llvm::Instruction *inst) {
  if (inst != nullptr && inst->getParent() != nullptr && inst->use_empty()) {
    inst->eraseFromParent();
  }
}

// 删掉只服务 overflow_arg_area store 的死计算链（典型是
// add(load @RSP, frameSize+8)）。只递归清理纯值指令，不碰 alloca / call /
// store；值还有别的使用者时立即停住。
void eraseDeadValueChain(llvm::Value *value) {
  auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
  if (inst == nullptr || inst->getParent() == nullptr || !inst->use_empty()) {
    return;
  }
  const bool removable =
      llvm::isa<llvm::LoadInst>(inst) || llvm::isa<llvm::BinaryOperator>(inst) ||
      llvm::isa<llvm::CastInst>(inst) || llvm::isa<llvm::GetElementPtrInst>(inst) ||
      llvm::isa<llvm::CmpInst>(inst) || llvm::isa<llvm::SelectInst>(inst) ||
      llvm::isa<llvm::PHINode>(inst) || llvm::isa<llvm::ExtractValueInst>(inst);
  if (!removable || inst->mayHaveSideEffects()) {
    return;
  }
  llvm::SmallVector<llvm::Value *, 4> operandList;
  for (llvm::Value *operand : inst->operands()) {
    operandList.push_back(operand);
  }
  std::set<llvm::Value *> operands(operandList.begin(), operandList.end());
  inst->eraseFromParent();
  for (llvm::Value *operand : operands) {
    eraseDeadValueChain(operand);
  }
}

// va_start 的 overflow_arg_area 只经过 caller-saved 临时寄存器中转（典型是
// lea rcx, [rsp+N]; store @RCX; store [va_list+8]），这个临时写入不是用户实参。
// 只对白名单里的整型临时寄存器尝试清理，绝不碰 RSP/RBP/callee-saved。
bool isCallerSavedScratchRegisterName(llvm::StringRef name) {
  if (name.size() >= 2 && name[0] == 'x') {
    unsigned number = 0;
    if (!name.drop_front(1).getAsInteger(10, number) && number <= 18) {
      return true;
    }
  }
  return name == "RAX" || name == "RCX" || name == "RDX" || name == "RSI" ||
         name == "RDI" || name == "R8" || name == "R9" || name == "R10" ||
         name == "R11";
}

bool isAArch64RegisterInRange(llvm::StringRef name, unsigned maxIndex) {
  if (name.size() != 2 || name[0] != 'x' || name[1] < '0' ||
      name[1] > '9') {
    return false;
  }
  return static_cast<unsigned>(name[1] - '0') <= maxIndex;
}

// llvm.* / notdec.* / notdec_native_* 是 lift/改写自己的辅助调用，不消费
// native 寄存器值；其它调用（含间接调用）都会把 caller-saved 临时寄存器冲掉。
bool isNativeHelperCall(const llvm::CallBase &call) {
  const llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr) {
    return false;
  }
  llvm::StringRef name = callee->getName();
  return callee->isIntrinsic() || name.starts_with("llvm.") ||
         name.starts_with("notdec.") || name.starts_with("notdec_native_");
}

enum class ScratchScanResult {
  Continue,
  Safe,
  Unsafe,
};

ScratchScanResult scanScratchRegisterUses(
    llvm::BasicBlock &block, llvm::BasicBlock::iterator begin,
    const llvm::StoreInst &regStore, const llvm::GlobalVariable &regGlobal) {
  for (auto it = begin; it != block.end(); ++it) {
    llvm::Instruction &inst = *it;
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (load->getPointerOperand()->stripPointerCasts() == &regGlobal) {
        return ScratchScanResult::Unsafe;
      }
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      // 回边重新扫本块时会再次遇到最初的这条 store，它没有覆盖自己。
      if (store == &regStore) {
        continue;
      }
      if (store->getPointerOperand()->stripPointerCasts() == &regGlobal &&
          store->getValueOperand()->getType() == regGlobal.getValueType()) {
        return ScratchScanResult::Safe;
      }
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      std::optional<NativeRegisterPartialReadInfo> read =
          parseNativeRegisterPartialRead(*call);
      if (read.has_value() && read->Global == &regGlobal) {
        return ScratchScanResult::Unsafe;
      }
      if (!isNativeHelperCall(*call)) {
        // AArch64 的 x0..x8 可能是调用实参或间接返回地址；若在调用前没有
        // 被完整覆写，旧值仍可能被消费，必须保守保留。x86_64 保持原行为。
        if (isAArch64RegisterInRange(regGlobal.getName(), 8)) {
          return ScratchScanResult::Unsafe;
        }
        return ScratchScanResult::Safe;
      }
      continue;
    }
    if (llvm::isa<llvm::ReturnInst>(inst)) {
      // RAX 与 AArch64 x0..x7 是返回值/参数寄存器，值可能被返回给调用者，
      // 必须保守保留。
      if (regGlobal.getName() == "RAX" ||
          isAArch64RegisterInRange(regGlobal.getName(), 7)) {
        return ScratchScanResult::Unsafe;
      }
      return ScratchScanResult::Safe;
    }
  }
  return ScratchScanResult::Continue;
}

// 从 regStore 之后做有界前向扫描：任何显式读取 @REG 都保守返回 false；
// 全宽覆写、普通调用（caller-saved 被冲掉）或非 RAX 返回则说明这条路径
// 不再观察旧值。块数超限同样保守返回 false。
bool overflowScratchStoreIsDeadAfter(llvm::StoreInst &regStore,
                                     const llvm::GlobalVariable &regGlobal) {
  constexpr std::size_t MaxBlocks = 256;
  llvm::BasicBlock *startBlock = regStore.getParent();
  if (startBlock == nullptr) {
    return false;
  }
  std::set<llvm::BasicBlock *> scannedFromStart;
  std::set<llvm::BasicBlock *> visited;
  std::vector<std::pair<llvm::BasicBlock *, bool>> worklist;
  visited.insert(startBlock);
  worklist.emplace_back(startBlock, false);
  while (!worklist.empty()) {
    auto [block, fromStart] = worklist.back();
    worklist.pop_back();
    if (block == nullptr) {
      continue;
    }
    if (fromStart && !scannedFromStart.insert(block).second) {
      continue;
    }
    auto begin =
        fromStart ? block->begin() : std::next(regStore.getIterator());
    ScratchScanResult result =
        scanScratchRegisterUses(*block, begin, regStore, regGlobal);
    if (result == ScratchScanResult::Unsafe) {
      return false;
    }
    if (result == ScratchScanResult::Safe) {
      continue;
    }
    for (llvm::BasicBlock *successor : llvm::successors(block)) {
      if (visited.insert(successor).second && visited.size() > MaxBlocks) {
        return false;
      }
      worklist.emplace_back(successor, true);
    }
  }
  return true;
}

void eraseDeadOverflowScratchRegStores(llvm::BasicBlock *block,
                                       llvm::Value *overflowValue) {
  if (block == nullptr || overflowValue == nullptr) {
    return;
  }
  std::vector<std::pair<llvm::StoreInst *, llvm::GlobalVariable *>> candidates;
  for (llvm::User *user : overflowValue->users()) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(user);
    if (store == nullptr || store->getParent() != block ||
        store->getValueOperand() != overflowValue || store->isVolatile() ||
        store->isAtomic()) {
      continue;
    }
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        store->getPointerOperand()->stripPointerCasts());
    if (global == nullptr || !global->hasMetadata("notdec.register") ||
        !isCallerSavedScratchRegisterName(global->getName())) {
      continue;
    }
    candidates.emplace_back(store, global);
  }
  for (auto &[store, global] : candidates) {
    if (overflowScratchStoreIsDeadAfter(*store, *global)) {
      store->eraseFromParent();
    }
  }
}

void applyPlan(FunctionPlan &plan, NativeVarArgRewriteSummary &summary) {
  llvm::Function &function = *plan.Function;

  // 1) 保存区 store（GP/XMM）及其只喂给它的读。
  for (const SaveStore &save : plan.GpSaves) {
    save.Store->eraseFromParent();
    ++summary.RegisterSavesRemoved;
  }
  for (const SaveStore &save : plan.GpSaves) {
    eraseIfDead(save.Source);
  }
  for (const SaveStore &save : plan.XmmSaves) {
    save.Store->eraseFromParent();
    ++summary.RegisterSavesRemoved;
  }
  for (const SaveStore &save : plan.XmmSaves) {
    eraseIfDead(save.Source);
  }

  // 2) 空块折叠：删掉 XMM 保存之后，AL 守卫的那条分支一侧变空。把
  //    "br i1 %c, %empty, %other"（%empty 只有一条到 %other 的跳转）折成直接
  //    跳到 %other 并删掉空块。空块折叠本身语义等价，标志/条件的死代码由后面
  //    的 InstCombine + 死 store 清理负责。
  {
    std::vector<llvm::BranchInst *> branches;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&inst)) {
        if (branch->isConditional()) {
          branches.push_back(branch);
        }
      }
    }
    for (llvm::BranchInst *branch : branches) {
      if (branch->getParent() == nullptr || !branch->isConditional()) {
        continue;
      }
      for (unsigned index = 0; index < 2; ++index) {
        llvm::BasicBlock *side = branch->getSuccessor(index);
        llvm::BasicBlock *other = branch->getSuccessor(1 - index);
        if (side == other || side->getSinglePredecessor() != branch->getParent()) {
          continue;
        }
        if (!side->getFirstNonPHIOrDbgOrAlloca()->isTerminator()) {
          continue;
        }
        auto *sideBranch = llvm::dyn_cast<llvm::BranchInst>(side->getTerminator());
        if (sideBranch == nullptr || sideBranch->isConditional() ||
            sideBranch->getSuccessor(0) == side) {
          continue;
        }
        llvm::IRBuilder<> builder(branch);
        builder.CreateBr(sideBranch->getSuccessor(0));
        branch->eraseFromParent();
        side->eraseFromParent();
        break;
      }
    }
  }

  // 3) 手写 va_list 初始化 → llvm.va_start：每个初始化点一个。同窗口有多个点时
  //    各自插在自己的 gp_offset store 前 —— 都插在窗口开头会把中间那次重新
  //    初始化挪到前面的调用之前，语义就不对了。
  //    llvm.va_start 是 llvm_anyptr_ty 重载 intrinsic：必须给出指针类型，否则
  //    getOrInsertDeclaration 解不出重载会崩。ap 指针直接取 gp_offset store 的
  //    pointer operand（编译器 4 个字段 store 共用同一个 ap）。
  llvm::Function *vaStart = llvm::Intrinsic::getOrInsertDeclaration(
      function.getParent(), llvm::Intrinsic::vastart,
      {llvm::PointerType::get(function.getContext(), 0)});
  for (const VaListWindow &window : plan.VaListWindows) {
    for (size_t index = 0; index < window.GpStores.size(); ++index) {
      llvm::Instruction *gpStore = window.GpStores[index];
      // 窗口的第一个点保持旧行为：插在该窗口最早的字段 store 前。剥离形态
      // 下 Step 0 的直接读可能比字段 store 更早，va_start 必须支配第一条
      // va_arg，所以取两者中更早的位置。
      llvm::Instruction *insertBefore =
          index == 0 ? window.FieldStores.front() : gpStore;
      if (index == 0 && plan.PeeledStep0Load != nullptr &&
          plan.PeeledStep0Load->getParent() == window.Block &&
          plan.PeeledStep0Load->comesBefore(insertBefore)) {
        insertBefore = plan.PeeledStep0Load;
      }
      llvm::IRBuilder<> builder(insertBefore);
      builder.CreateCall(
          vaStart, {llvm::cast<llvm::StoreInst>(gpStore)->getPointerOperand()});
      ++summary.VaStartCallsInserted;
    }
  }
  // 记下 va_list 指针：字段 store 马上会被删掉，不能之后再从 store 上取。
  llvm::Value *peeledVaListPointer = nullptr;
  if (!plan.PeeledGpSteps.empty()) {
    peeledVaListPointer = llvm::cast<llvm::StoreInst>(
                              plan.VaListWindows.front().GpStores.front())
                              ->getPointerOperand();
  }
  for (const VaListWindow &window : plan.VaListWindows) {
    std::set<std::pair<llvm::BasicBlock *, llvm::Value *>> deadOverflowValues;
    for (llvm::Instruction *store : window.FieldStores) {
      auto *storeInst = llvm::dyn_cast<llvm::StoreInst>(store);
      std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
          storeInst == nullptr
              ? std::nullopt
              : frameSlot(storeInst->getPointerOperand());
      if (slot && slot->second == window.GpOffset + 8) {
        deadOverflowValues.insert(
            {storeInst->getParent(), storeInst->getValueOperand()});
      }
      if (store->getParent() != nullptr) {
        store->eraseFromParent();
        ++summary.VaListFieldStoresRemoved;
      }
    }
    for (const auto &[block, value] : deadOverflowValues) {
      eraseDeadOverflowScratchRegStores(block, value);
      eraseDeadValueChain(value);
    }
  }

  // 3b) 剥离的 GP va_arg：把保存区直读换成 va_arg，并删掉手工推进写。
  if (peeledVaListPointer != nullptr) {
    for (const PeeledGpStep &step : plan.PeeledGpSteps) {
      if (step.Load == nullptr || step.Load->getParent() == nullptr) {
        continue;
      }
      llvm::IRBuilder<> builder(step.Load);
      llvm::Value *vaArg =
          builder.CreateVAArg(peeledVaListPointer, step.Load->getType());
      step.Load->replaceAllUsesWith(vaArg);
      step.Load->eraseFromParent();
      if (step.GpBumpStore != nullptr &&
          step.GpBumpStore->getParent() != nullptr) {
        step.GpBumpStore->eraseFromParent();
      }
    }
  }

  // 4) AL 测试链的清理由后续管线负责：标志寄存器 store 会被 SSA 阶段的死 store
  //    清理删掉，随后 partial_read(.i8 @RAX) 变成没人用的死读，被
  //    removeDeadPartialReads / eraseDeadRegisterReads 收掉。这里不再自己扫，
  //    避免和"空块折叠已经删掉整块指令"相互踩到悬空指针。

  // 5) metadata：签名推断（shapeForInternalFunction）只认这个标记。
  {
    llvm::LLVMContext &context = function.getContext();
    std::vector<llvm::Metadata *> fields{
        llvm::MDString::get(
            context, "fixed_gp=" + std::to_string(plan.Info.FixedGp)),
        llvm::MDString::get(
            context, "fixed_fp=" + std::to_string(plan.Info.FixedFp)),
        llvm::MDString::get(
            context,
            "save_area=" + std::to_string(plan.Info.SaveAreaOffset)),
        llvm::MDString::get(
            context, "va_list=" + std::to_string(plan.Info.VaListOffset)),
        llvm::MDString::get(context, "saved=" + plan.Info.SavedRegisters),
        llvm::MDString::get(context, "source=x86_64_sysv_pattern"),
    };
    function.setMetadata(VarArgMetadataName, llvm::MDNode::get(context, fields));
  }
  ++summary.FunctionsRewritten;
  summary.RewrittenFunctions.push_back(function.getName().str());
}

// Win64 变参序言：MSVC UCRT 的 printf/fprintf 包装会把参数寄存器
// RCX/RDX/R8/R9 保存到 caller 分配的 32B shadow space（入口 RSP+8..+32），
// 然后把入口 RSP+8*(k+1) 作为 va_start 地址交给 __stdio_common_vfprintf 等
// 消费者（Od 先落局部栈槽，O2 直接进寄存器/调用）。“k” 是固定 GP 参数个数。
constexpr std::array<llvm::StringRef, 4> Win64GpArgOrder = {
    "RCX", "RDX", "R8", "R9"};

struct Win64SaveStore {
  int Index = -1;
  uint64_t Offset = 0;
  llvm::StoreInst *Store = nullptr;
  llvm::Instruction *Source = nullptr;
};

struct Win64VaStartCandidate {
  llvm::Instruction *Value = nullptr;
  uint64_t Offset = 0;
};

struct Win64FunctionPlan {
  llvm::Function *Function = nullptr;
  uint64_t FixedGp = 0;
  uint64_t FirstVarArgOffset = 0;
  NativeVarArgInfo Info;
  std::vector<Win64SaveStore> VarArgSaves;
  std::vector<Win64VaStartCandidate> Candidates;
  std::map<uint64_t, std::vector<llvm::Instruction *>> FixedSlotAccesses;
};

uint64_t win64AccessByteSize(llvm::Type *type) {
  if (type == nullptr) {
    return 0;
  }
  if (auto *integer = llvm::dyn_cast<llvm::IntegerType>(type)) {
    return (integer->getBitWidth() + 7) / 8;
  }
  if (type->isPointerTy()) {
    return 8;
  }
  return 0;
}

std::optional<int64_t> win64EntryStackOffset(
    const NativeStackAddressAnalysis &stackAddresses, llvm::Value *value) {
  if (value == nullptr) {
    return std::nullopt;
  }
  std::optional<NativeStackAddress> address;
  if (value->getType()->isPointerTy()) {
    address = stackAddresses.addressForPointer(value);
  } else if (value->getType()->isIntegerTy(64)) {
    address = stackAddresses.addressForIntegerValue(value);
  } else {
    return std::nullopt;
  }
  if (!address ||
      address->Kind != NativeStackAddressKind::EntryStackPointer) {
    return std::nullopt;
  }
  return address->Offset;
}

struct Win64RegisterRead {
  llvm::StringRef Name;
  unsigned Width = 0;
};

std::optional<Win64RegisterRead> win64RegisterRead(llvm::Value *value) {
  value = stripValueCasts(value);
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        load->getPointerOperand()->stripPointerCasts());
    auto *integer = llvm::dyn_cast<llvm::IntegerType>(load->getType());
    if (global != nullptr && global->hasMetadata("notdec.register") &&
        integer != nullptr) {
      return Win64RegisterRead{global->getName(), integer->getBitWidth()};
    }
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
    std::optional<NativeRegisterPartialReadInfo> partial =
        parseNativeRegisterPartialRead(*call);
    if (partial && partial->Global != nullptr) {
      return Win64RegisterRead{partial->Global->getName(),
                               partial->ReadWidth};
    }
  }
  return std::nullopt;
}

// va_start 地址的“值用途”：写入局部栈槽、非 RSP 寄存器，或作为实参传给
// 真实调用。只喂给 inttoptr+load/store 的地址计算不算候选。
bool win64ValueEscapesAsVaStart(llvm::Value *value,
                                llvm::GlobalVariable *rspGlobal,
                                std::set<llvm::Value *> &seen) {
  if (value == nullptr || !seen.insert(value).second) {
    return false;
  }
  for (llvm::User *user : value->users()) {
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(user)) {
      if (win64ValueEscapesAsVaStart(cast, rspGlobal, seen)) {
        return true;
      }
      continue;
    }
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(user)) {
      if (win64ValueEscapesAsVaStart(freeze, rspGlobal, seen)) {
        return true;
      }
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
      if (store->getValueOperand() != value) {
        continue;
      }
      auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
          store->getPointerOperand()->stripPointerCasts());
      if (global != nullptr && global == rspGlobal) {
        continue;
      }
      return true;
    }
    if (llvm::isa<llvm::LoadInst>(user)) {
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
      if (isNativeHelperCall(*call)) {
        continue;
      }
      return true;
    }
  }
  return false;
}

bool win64HasRemainingAddressUse(
    llvm::Value *root,
    const std::set<llvm::StoreInst *> &deletedStores) {
  std::set<llvm::Value *> seen;
  std::vector<llvm::Value *> worklist{root};
  while (!worklist.empty()) {
    llvm::Value *current = worklist.back();
    worklist.pop_back();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    for (llvm::User *user : current->users()) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->getPointerOperand() == current) {
          return true;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getPointerOperand() != current) {
          continue;
        }
        if (deletedStores.count(store) == 0) {
          return true;
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::CastInst>(user)) {
        worklist.push_back(cast);
        continue;
      }
      if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(user)) {
        worklist.push_back(freeze);
        continue;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
        worklist.push_back(gep);
        continue;
      }
    }
  }
  return false;
}

bool isKnownWin64VaListConsumerName(llvm::StringRef name) {
  for (llvm::StringRef needle : {"vprintf", "vfprintf", "vsprintf",
                                 "vsnprintf", "__stdio_common_v"}) {
    if (name.contains(needle)) {
      return true;
    }
  }
  return false;
}

bool hasDirectWin64VaListConsumerCall(llvm::Function &function) {
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    if (call == nullptr) {
      continue;
    }
    const llvm::Function *callee = call->getCalledFunction();
    if (callee == nullptr || callee->isIntrinsic()) {
      continue;
    }
    llvm::StringRef name = callee->getName();
    if (name.starts_with("notdec.") || name.starts_with("llvm.")) {
      continue;
    }
    if (isKnownWin64VaListConsumerName(name)) {
      return true;
    }
  }
  return false;
}

bool win64FixedSlotAddressEscapes(
    llvm::Value *value, uint64_t slot,
    const NativeStackAddressAnalysis &stackAddresses,
    std::set<llvm::Value *> &seen) {
  if (value == nullptr || !seen.insert(value).second) {
    return false;
  }
  for (llvm::User *user : value->users()) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
      if (load->getPointerOperand() != value) {
        return true;
      }
      std::optional<int64_t> offset =
          win64EntryStackOffset(stackAddresses, load->getPointerOperand());
      uint64_t size = win64AccessByteSize(load->getType());
      if (!offset || *offset < 8 ||
          static_cast<uint64_t>(*offset) != slot || size == 0 || size > 8) {
        return true;
      }
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
      if (store->getPointerOperand() != value) {
        return true;
      }
      std::optional<int64_t> offset =
          win64EntryStackOffset(stackAddresses, store->getPointerOperand());
      uint64_t size = win64AccessByteSize(store->getValueOperand()->getType());
      if (!offset || *offset < 8 ||
          static_cast<uint64_t>(*offset) != slot || size == 0 || size > 8) {
        return true;
      }
      continue;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(user)) {
      if (win64FixedSlotAddressEscapes(cast, slot, stackAddresses, seen)) {
        return true;
      }
      continue;
    }
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(user)) {
      if (win64FixedSlotAddressEscapes(freeze, slot, stackAddresses, seen)) {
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
      return true;
    }
    return true;
  }
  return false;
}

std::optional<Win64FunctionPlan>
analyzeWin64Function(llvm::Function &function) {
  llvm::Module *module = function.getParent();
  if (module == nullptr || function.isDeclaration() || function.empty()) {
    return std::nullopt;
  }
  llvm::GlobalVariable *rsp = findNativeStackPointerGlobal(*module, "RSP");
  if (rsp == nullptr) {
    return std::nullopt;
  }
  NativeStackAddressAnalysis stackAddresses(function, rsp, "RSP");

  Win64FunctionPlan plan;
  plan.Function = &function;

  // 1) 收集入口块（首个真实 call 之前）的参数寄存器保存。
  std::map<uint64_t, Win64SaveStore> savesByOffset;
  std::set<uint64_t> invalidSaveOffsets;
  llvm::BasicBlock &entry = function.getEntryBlock();
  for (llvm::Instruction &instruction : entry) {
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      const llvm::Function *callee = call->getCalledFunction();
      bool helper =
          callee != nullptr &&
          (callee->isIntrinsic() || callee->getName().starts_with("llvm.") ||
           callee->getName().starts_with("notdec.") ||
           callee->getName().starts_with("notdec_native_"));
      if (!helper) {
        break;
      }
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    if (store == nullptr) {
      continue;
    }
    std::optional<int64_t> offset =
        win64EntryStackOffset(stackAddresses, store->getPointerOperand());
    if (!offset || *offset < 8 || *offset > 32 ||
        (*offset - 8) % 8 != 0) {
      continue;
    }
    uint64_t slot = static_cast<uint64_t>(*offset);
    uint64_t index = (slot - 8) / 8;
    std::optional<Win64RegisterRead> read =
        win64RegisterRead(store->getValueOperand());
    bool matches =
        store->getValueOperand()->getType()->isIntegerTy(64) && read &&
        read->Width == 64 && read->Name == Win64GpArgOrder[index];
    if (!matches || savesByOffset.count(slot) != 0) {
      invalidSaveOffsets.insert(slot);
      continue;
    }
    Win64SaveStore save;
    save.Index = static_cast<int>(index);
    save.Offset = slot;
    save.Store = store;
    save.Source = llvm::dyn_cast<llvm::Instruction>(store->getValueOperand());
    savesByOffset.emplace(slot, save);
  }

  // 2) 收集 va_start 地址计算候选（同一 firstVarArgOffset 的等价指令允许并存）。
  std::vector<Win64VaStartCandidate> rawCandidates;
  std::set<llvm::Instruction *> rawCandidateSet;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (llvm::isa<llvm::PHINode>(&instruction) ||
        instruction.use_empty()) {
      continue;
    }
    llvm::Type *type = instruction.getType();
    if (!type->isIntegerTy(64) && !type->isPointerTy()) {
      continue;
    }
    std::optional<int64_t> offset =
        win64EntryStackOffset(stackAddresses, &instruction);
    if (!offset || *offset < 8 || *offset > 32 ||
        (*offset - 8) % 8 != 0) {
      continue;
    }
    std::set<llvm::Value *> seen;
    if (!win64ValueEscapesAsVaStart(&instruction, rsp, seen)) {
      continue;
    }
    rawCandidates.push_back(
        Win64VaStartCandidate{&instruction, static_cast<uint64_t>(*offset)});
    rawCandidateSet.insert(&instruction);
  }

  // 纯 cast 链上的内层地址值由外层候选统一替换，避免同一计算插两次 va_start。
  std::vector<Win64VaStartCandidate> candidates;
  for (const Win64VaStartCandidate &candidate : rawCandidates) {
    bool passthroughOnly = true;
    bool sawUser = false;
    for (llvm::User *user : candidate.Value->users()) {
      auto *userInstruction = llvm::dyn_cast<llvm::Instruction>(user);
      bool passthrough =
          userInstruction != nullptr && rawCandidateSet.count(userInstruction) != 0 &&
          (llvm::isa<llvm::CastInst>(userInstruction) ||
           llvm::isa<llvm::FreezeInst>(userInstruction));
      if (!passthrough) {
        passthroughOnly = false;
        break;
      }
      sawUser = true;
    }
    if (passthroughOnly && sawUser) {
      continue;
    }
    candidates.push_back(candidate);
  }
  if (candidates.empty()) {
    return std::nullopt;
  }

  // 1) 必须是唯一的 firstVarArgOffset。
  std::set<uint64_t> candidateOffsets;
  for (const Win64VaStartCandidate &candidate : candidates) {
    candidateOffsets.insert(candidate.Offset);
  }
  if (candidateOffsets.size() != 1) {
    return std::nullopt;
  }
  const uint64_t firstVarArgOffset = *candidateOffsets.begin();
  const uint64_t fixedGp = firstVarArgOffset / 8 - 1;
  plan.FirstVarArgOffset = firstVarArgOffset;
  plan.FixedGp = fixedGp;
  plan.Candidates = std::move(candidates);

  // 2) 入口块连续保存完整的变参后缀 R_k..R_3。
  std::string saved;
  for (uint64_t index = fixedGp; index < Win64GpArgOrder.size(); ++index) {
    uint64_t slot = 8 * (index + 1);
    auto found = savesByOffset.find(slot);
    if (found == savesByOffset.end() ||
        invalidSaveOffsets.count(slot) != 0) {
      return std::nullopt;
    }
    plan.VarArgSaves.push_back(found->second);
    if (!saved.empty()) {
      saved += ",";
    }
    saved += Win64GpArgOrder[index].str();
  }
  plan.Info.FixedGp = fixedGp;
  plan.Info.FixedFp = 0;
  plan.Info.SaveAreaOffset = 0;
  plan.Info.VaListOffset = 0;
  plan.Info.SavedRegisters = saved;

  // 3) 变参后缀槽内不能存在直接 load（否则更像普通参数 home 读回）。
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr) {
      continue;
    }
    std::optional<int64_t> offset =
        win64EntryStackOffset(stackAddresses, load->getPointerOperand());
    if (!offset || *offset < 0) {
      continue;
    }
    uint64_t size = win64AccessByteSize(load->getType());
    if (size == 0) {
      size = 1;
    }
    uint64_t low = static_cast<uint64_t>(*offset);
    uint64_t high = low + size;
    if (high > firstVarArgOffset && low < 40) {
      return std::nullopt;
    }
  }

  // 4) k==3 只保存了 R9，必须看到已知 va_list 消费者调用，避免把普通
  //    4 参函数取 &arg4 误判成变参。
  if (fixedGp == 3 && !hasDirectWin64VaListConsumerCall(function)) {
    return std::nullopt;
  }

  // 候选 V 在删掉变参后缀保存后不应再承担其它内存地址用途。
  std::set<llvm::StoreInst *> deletedStores;
  for (const Win64SaveStore &save : plan.VarArgSaves) {
    deletedStores.insert(save.Store);
  }
  for (const Win64VaStartCandidate &candidate : plan.Candidates) {
    if (win64HasRemainingAddressUse(candidate.Value, deletedStores)) {
      return std::nullopt;
    }
  }

  // 5) 固定参数 0..k-1 的 shadow 槽：只有直接 load/store 才本地化。
  std::map<uint64_t, std::vector<llvm::Instruction *>> slotAccesses;
  std::set<uint64_t> escapedSlots;
  auto fixedSlotForOffset = [&](int64_t offset) -> std::optional<uint64_t> {
    if (offset < 8 || static_cast<uint64_t>(offset) >= firstVarArgOffset) {
      return std::nullopt;
    }
    uint64_t value = static_cast<uint64_t>(offset);
    if ((value - 8) % 8 != 0) {
      return std::nullopt;
    }
    return value;
  };
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      std::optional<int64_t> offset =
          win64EntryStackOffset(stackAddresses, load->getPointerOperand());
      if (!offset) {
        continue;
      }
      std::optional<uint64_t> slot = fixedSlotForOffset(*offset);
      if (!slot) {
        continue;
      }
      uint64_t size = win64AccessByteSize(load->getType());
      if (static_cast<uint64_t>(*offset) != *slot || size == 0 ||
          size > 8) {
        escapedSlots.insert(*slot);
        continue;
      }
      slotAccesses[*slot].push_back(&instruction);
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      std::optional<int64_t> offset =
          win64EntryStackOffset(stackAddresses, store->getPointerOperand());
      if (!offset) {
        continue;
      }
      std::optional<uint64_t> slot = fixedSlotForOffset(*offset);
      if (!slot) {
        continue;
      }
      uint64_t size = win64AccessByteSize(store->getValueOperand()->getType());
      if (static_cast<uint64_t>(*offset) != *slot || size == 0 ||
          size > 8) {
        escapedSlots.insert(*slot);
        continue;
      }
      slotAccesses[*slot].push_back(&instruction);
    }
  }
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    llvm::Type *type = instruction.getType();
    if (!type->isIntegerTy(64) && !type->isPointerTy()) {
      continue;
    }
    std::optional<int64_t> offset =
        win64EntryStackOffset(stackAddresses, &instruction);
    if (!offset) {
      continue;
    }
    std::optional<uint64_t> slot = fixedSlotForOffset(*offset);
    if (!slot) {
      continue;
    }
    std::set<llvm::Value *> seen;
    if (win64FixedSlotAddressEscapes(&instruction, *slot, stackAddresses,
                                     seen)) {
      escapedSlots.insert(*slot);
    }
  }
  for (auto &[slot, accesses] : slotAccesses) {
    if (escapedSlots.count(slot) != 0 || accesses.empty()) {
      continue;
    }
    plan.FixedSlotAccesses.emplace(slot, std::move(accesses));
  }
  return plan;
}

llvm::Function *getOrCreateNativeFrameKeepFunction(llvm::Module &module) {
  constexpr llvm::StringLiteral keepName = NativeFrameKeepIntrinsicName;
  llvm::LLVMContext &context = module.getContext();
  auto *pointerType = llvm::PointerType::get(context, 0);
  auto *keepType = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                           {pointerType}, false);
  llvm::Function *keep = module.getFunction(keepName);
  if (keep != nullptr) {
    return keep->getFunctionType() == keepType ? keep : nullptr;
  }
  return llvm::Function::Create(keepType, llvm::GlobalValue::ExternalLinkage,
                                keepName, module);
}

void applyWin64Plan(Win64FunctionPlan &plan,
                    NativeVarArgRewriteSummary &summary) {
  llvm::Function &function = *plan.Function;
  llvm::Module *module = function.getParent();
  llvm::LLVMContext &context = function.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::BasicBlock &entry = function.getEntryBlock();

  // 1) 删除变参后缀的保存 store、死寄存器读和死地址链。
  for (const Win64SaveStore &save : plan.VarArgSaves) {
    if (save.Store == nullptr || save.Store->getParent() == nullptr) {
      continue;
    }
    llvm::Value *pointer = save.Store->getPointerOperand();
    save.Store->eraseFromParent();
    ++summary.RegisterSavesRemoved;
    if (save.Source != nullptr) {
      eraseIfDead(save.Source);
    }
    eraseDeadValueChain(pointer);
  }

  // 2) 固定参数的 shadow 槽本地化到 notdec_stack.shadow.<off>。
  for (auto &[offset, accesses] : plan.FixedSlotAccesses) {
    std::string name = "notdec_stack.shadow." + std::to_string(offset);
    llvm::AllocaInst *shadow = nullptr;
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
        if (alloca != nullptr && alloca->hasName() &&
            alloca->getName() == name) {
          shadow = alloca;
          break;
        }
      }
      if (shadow != nullptr) {
        break;
      }
    }
    if (shadow == nullptr) {
      llvm::IRBuilder<> entryBuilder(&entry, entry.begin());
      shadow = entryBuilder.CreateAlloca(llvm::ArrayType::get(i8Type, 8),
                                         nullptr, name);
      shadow->setAlignment(llvm::Align(8));
      if (llvm::Function *keep =
              getOrCreateNativeFrameKeepFunction(*module)) {
        llvm::IRBuilder<> keepBuilder(shadow->getParent(),
                                      std::next(shadow->getIterator()));
        keepBuilder.CreateCall(keep, {shadow});
      }
    }
    for (llvm::Instruction *access : accesses) {
      if (access == nullptr || access->getParent() == nullptr) {
        continue;
      }
      llvm::Value *oldPointer = nullptr;
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(access)) {
        oldPointer = load->getPointerOperand();
        load->setOperand(0, shadow);
      } else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(access)) {
        oldPointer = store->getPointerOperand();
        store->setOperand(1, shadow);
      }
      if (oldPointer != nullptr) {
        eraseDeadValueChain(oldPointer);
      }
    }
  }

  // 3) va_list alloca 与 llvm.va_start：每个地址计算点一个（同一 va_list）。
  llvm::IRBuilder<> allocaBuilder(&entry, entry.begin());
  llvm::AllocaInst *vaList = allocaBuilder.CreateAlloca(
      ptrType, nullptr, "notdec.va_list");
  vaList->setAlignment(llvm::Align(8));
  llvm::Function *vaStart = llvm::Intrinsic::getOrInsertDeclaration(
      module, llvm::Intrinsic::vastart,
      {llvm::PointerType::get(context, 0)});
  for (const Win64VaStartCandidate &candidate : plan.Candidates) {
    llvm::Instruction *value = candidate.Value;
    if (value == nullptr || value->getParent() == nullptr) {
      continue;
    }
    if (!value->getType()->isIntegerTy(64) && !value->getType()->isPointerTy()) {
      continue;
    }
    llvm::IRBuilder<> builder(value);
    builder.CreateCall(vaStart, {vaList});
    ++summary.VaStartCallsInserted;
    llvm::LoadInst *loaded =
        builder.CreateLoad(ptrType, vaList, "notdec.va_list.val");
    loaded->setAlignment(llvm::Align(8));
    llvm::Value *replacement = loaded;
    if (value->getType()->isIntegerTy()) {
      replacement = builder.CreatePtrToInt(loaded, value->getType(),
                                           "notdec.va_list.int");
    }
    value->replaceAllUsesWith(replacement);
    eraseDeadValueChain(value);
  }

  // 4) metadata：签名推断只认这个标记。
  {
    std::vector<llvm::Metadata *> fields{
        llvm::MDString::get(
            context, "fixed_gp=" + std::to_string(plan.Info.FixedGp)),
        llvm::MDString::get(
            context, "fixed_fp=" + std::to_string(plan.Info.FixedFp)),
        llvm::MDString::get(
            context,
            "save_area=" + std::to_string(plan.Info.SaveAreaOffset)),
        llvm::MDString::get(
            context, "va_list=" + std::to_string(plan.Info.VaListOffset)),
        llvm::MDString::get(context, "saved=" + plan.Info.SavedRegisters),
        llvm::MDString::get(context, "source=x86_64_win64_pattern"),
    };
    function.setMetadata(VarArgMetadataName, llvm::MDNode::get(context, fields));
  }
  ++summary.FunctionsRewritten;
  summary.RewrittenFunctions.push_back(function.getName().str());
}

void attachWin64VarArgMetadata(llvm::Function &function,
                               const NativeVarArgInfo &info) {
  llvm::LLVMContext &context = function.getContext();
  std::vector<llvm::Metadata *> fields{
      llvm::MDString::get(context,
                          "fixed_gp=" + std::to_string(info.FixedGp)),
      llvm::MDString::get(context,
                          "fixed_fp=" + std::to_string(info.FixedFp)),
      llvm::MDString::get(
          context, "save_area=" + std::to_string(info.SaveAreaOffset)),
      llvm::MDString::get(context,
                          "va_list=" + std::to_string(info.VaListOffset)),
      llvm::MDString::get(context, "saved=" + info.SavedRegisters),
      llvm::MDString::get(context, "source=x86_64_win64_pattern"),
  };
  function.setMetadata(VarArgMetadataName, llvm::MDNode::get(context, fields));
}

// AArch64 AAPCS64 变参序言：GCC/Clang 在入口把变参寄存器后缀保存到
// notdec_stack.native 的连续区域，再用 5 个字段 store 初始化 32B
// struct __va_list（__stack/__gr_top/__vr_top/__gr_offs/__vr_offs）。
constexpr std::array<llvm::StringRef, 8> AArch64GpArgOrder = {
    "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7"};
constexpr std::array<llvm::StringRef, 8> AArch64FloatArgOrder = {
    "z0", "z1", "z2", "z3", "z4", "z5", "z6", "z7"};
constexpr uint64_t AArch64VaListSize = 32;
constexpr std::array<uint64_t, 5> AArch64VaListFieldOffsets = {
    0, 8, 16, 24, 28};

int aarch64GpArgIndex(llvm::StringRef name) {
  for (size_t index = 0; index < AArch64GpArgOrder.size(); ++index) {
    if (AArch64GpArgOrder[index] == name) {
      return static_cast<int>(index);
    }
  }
  return -1;
}

int aarch64FloatArgIndex(llvm::StringRef name) {
  for (size_t index = 0; index < AArch64FloatArgOrder.size(); ++index) {
    if (AArch64FloatArgOrder[index] == name) {
      return static_cast<int>(index);
    }
  }
  return -1;
}

int aarch64FieldIndex(uint64_t relativeOffset) {
  for (size_t index = 0; index < AArch64VaListFieldOffsets.size(); ++index) {
    if (AArch64VaListFieldOffsets[index] == relativeOffset) {
      return static_cast<int>(index);
    }
  }
  return -1;
}

struct AArch64RegisterRead {
  llvm::StringRef Name;
  unsigned Width = 0;
  uint64_t BitOffset = 0;
  llvm::GlobalVariable *Global = nullptr;
};

std::optional<AArch64RegisterRead> aarch64RegisterRead(llvm::Value *value) {
  value = stripValueCasts(value);
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        load->getPointerOperand()->stripPointerCasts());
    auto *integer = llvm::dyn_cast<llvm::IntegerType>(load->getType());
    if (global != nullptr && global->hasMetadata("notdec.register") &&
        integer != nullptr) {
      return AArch64RegisterRead{global->getName(), integer->getBitWidth(), 0,
                                 global};
    }
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
    std::optional<NativeRegisterPartialReadInfo> partial =
        parseNativeRegisterPartialRead(*call);
    if (partial && partial->Global != nullptr) {
      return AArch64RegisterRead{partial->Global->getName(),
                                 partial->ReadWidth, partial->BitOffset,
                                 partial->Global};
    }
  }
  return std::nullopt;
}

struct AArch64SaveStore {
  int Index = -1;
  uint64_t Offset = 0;
  llvm::StoreInst *Store = nullptr;
  llvm::Instruction *Source = nullptr;
  llvm::Value *SourceValue = nullptr;
};

struct AArch64VaListWindow {
  llvm::BasicBlock *Block = nullptr;
  uint64_t VaListOffset = 0;
  std::array<llvm::StoreInst *, 5> Fields{};
  std::vector<llvm::StoreInst *> OrderedFieldStores;
  llvm::Instruction *Anchor = nullptr;
  // GCC -O1 单 GP va_arg 折叠形态：va_list 初始化后直接读取保存区槽位的
  // 标量整数 load，重写时替换成 llvm.va_arg。
  llvm::LoadInst *FoldedSingleGpVaArgLoad = nullptr;
  // 折叠地址计算（__gr_top - 8）额外写入的临时寄存器 store；已证明在同一
  // 基本块内被后续完整覆盖（完整 store 或覆盖满宽的 partial_write 组合）
  // 后才进入这里，重写时先删除这些 store 再清掉地址计算链。
  std::vector<llvm::StoreInst *> DeadFoldedAddressRegisterStores;
};

// 调用点是否把寄存器 global 写死后再也不读。`regStore` 把折叠地址写入
// `!notdec.register` 的寄存器 global @REG；若同一基本块内，在该 store
// 之后、任何读取 @REG 或普通 call / 终结符之前，@REG 的全部位被完整覆盖
// （整宽 store，或覆盖满宽的 partial_write 组合），则该 store 已死。
bool isDeadFoldedAddressRegisterStore(llvm::StoreInst *regStore,
                                      llvm::Instruction *binary) {
  if (regStore == nullptr || binary == nullptr ||
      regStore->isVolatile() || regStore->isAtomic() ||
      regStore->getValueOperand() != binary) {
    return false;
  }
  llvm::BasicBlock *block = binary->getParent();
  if (block == nullptr || regStore->getParent() != block) {
    return false;
  }
  auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
      regStore->getPointerOperand()->stripPointerCasts());
  if (global == nullptr || !global->hasMetadata("notdec.register")) {
    return false;
  }
  auto *integerType =
      llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
  if (integerType == nullptr) {
    return false;
  }
  const uint32_t fullWidth = integerType->getBitWidth();
  if (fullWidth == 0 || fullWidth > 64) {
    return false;
  }
  auto *storedType =
      llvm::dyn_cast<llvm::IntegerType>(regStore->getValueOperand()->getType());
  if (storedType == nullptr || storedType->getBitWidth() != fullWidth) {
    return false;
  }
  const uint64_t fullMask =
      fullWidth == 64 ? ~uint64_t{0} : ((uint64_t{1} << fullWidth) - 1);
  uint64_t coveredMask = 0;
  auto accessPointerIsRegister = [&](llvm::Value *pointer) {
    if (pointer == nullptr || !pointer->getType()->isPointerTy()) {
      return false;
    }
    return llvm::getUnderlyingObject(pointer->stripPointerCasts()) == global;
  };
  auto usesGlobalPointer = [&](llvm::Instruction &instruction) {
    for (llvm::Value *operand : instruction.operands()) {
      if (accessPointerIsRegister(operand)) {
        return true;
      }
    }
    return false;
  };
  auto next = std::next(regStore->getIterator());
  for (; next != block->end(); ++next) {
    llvm::Instruction &instruction = *next;
    if (instruction.isTerminator()) {
      return false;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      if (accessPointerIsRegister(store->getPointerOperand())) {
        // 只有直接写 global 自身（0 偏移）且覆盖满宽才算完整覆写；
        // 经非零偏移 GEP 别名到 global 的写保守放弃。
        if (store->getPointerOperand()->stripPointerCasts() != global) {
          return false;
        }
        if (store->isVolatile() || store->isAtomic()) {
          return false;
        }
        auto *valueType =
            llvm::dyn_cast<llvm::IntegerType>(store->getValueOperand()->getType());
        return valueType != nullptr &&
               valueType->getBitWidth() == fullWidth;
      }
      if (usesGlobalPointer(instruction)) {
        return false;
      }
      continue;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      if (accessPointerIsRegister(load->getPointerOperand())) {
        return false;
      }
      if (usesGlobalPointer(instruction)) {
        return false;
      }
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      std::optional<NativeRegisterPartialWriteInfo> partial =
          parseNativeRegisterPartialWrite(*call);
      if (!partial) {
        return false;
      }
      if (partial->Global != global) {
        if (usesGlobalPointer(instruction)) {
          return false;
        }
        continue;
      }
      if (partial->FullWidth != fullWidth || partial->WriteWidth == 0 ||
          partial->BitOffset >= fullWidth ||
          partial->BitOffset + partial->WriteWidth > fullWidth) {
        return false;
      }
      for (uint64_t bit = 0; bit < partial->WriteWidth; ++bit) {
        coveredMask |= uint64_t{1} << (partial->BitOffset + bit);
      }
      if ((coveredMask & fullMask) == fullMask) {
        return true;
      }
      continue;
    }
    if (usesGlobalPointer(instruction)) {
      return false;
    }
  }
  return false;
}

struct AArch64FunctionPlan {
  llvm::Function *Function = nullptr;
  llvm::AllocaInst *Frame = nullptr;
  uint64_t FrameSize = 0;
  NativeVarArgInfo Info;
  std::vector<AArch64SaveStore> GpSaves;
  std::vector<AArch64SaveStore> FloatSaves;
  std::vector<AArch64VaListWindow> VaListWindows;
};

struct AArch64EntrySaves {
  std::map<int, AArch64SaveStore> GpByIndex;
  std::map<int, AArch64SaveStore> FloatByIndex;
  std::set<uint64_t> GpOffsets;
  std::set<uint64_t> FloatOffsets;
};

std::optional<std::pair<llvm::AllocaInst *, uint64_t>>
findAArch64Frame(llvm::Function &function) {
  llvm::AllocaInst *frame = nullptr;
  uint64_t frameSize = 0;
  for (llvm::Instruction &inst : function.getEntryBlock()) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst);
    if (alloca == nullptr || !alloca->hasName() ||
        alloca->getName() != "notdec_stack.native") {
      continue;
    }
    auto *array = llvm::dyn_cast<llvm::ArrayType>(alloca->getAllocatedType());
    if (array == nullptr) {
      continue;
    }
    auto *element = llvm::dyn_cast<llvm::IntegerType>(array->getElementType());
    if (element == nullptr || element->getBitWidth() != 8) {
      continue;
    }
    if (frame != nullptr) {
      return std::nullopt;
    }
    frame = alloca;
    frameSize = array->getNumElements();
  }
  if (frame == nullptr) {
    return std::nullopt;
  }
  return std::make_pair(frame, frameSize);
}

std::optional<AArch64EntrySaves> collectAArch64EntrySaves(
    llvm::Function &function, llvm::AllocaInst *frame, uint64_t frameSize) {
  AArch64EntrySaves saves;
  std::set<llvm::GlobalVariable *> writtenGlobals;
  auto registerGlobalForPointer =
      [](llvm::Value *pointer) -> llvm::GlobalVariable * {
    if (pointer == nullptr || !pointer->getType()->isPointerTy()) {
      return nullptr;
    }
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        llvm::getUnderlyingObject(pointer->stripPointerCasts()));
    if (global == nullptr || !global->hasMetadata("notdec.register")) {
      return nullptr;
    }
    return global;
  };
  llvm::BasicBlock &entry = function.getEntryBlock();
  for (llvm::Instruction &inst : entry) {
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (!isNativeHelperCall(*call)) {
        break;
      }
      std::optional<NativeRegisterPartialWriteInfo> partial =
          parseNativeRegisterPartialWrite(*call);
      if (partial && partial->Global != nullptr) {
        writtenGlobals.insert(partial->Global);
      }
    }
    if (auto *registerStore = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (llvm::GlobalVariable *global = registerGlobalForPointer(
              registerStore->getPointerOperand())) {
        writtenGlobals.insert(global);
      }
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr || store->isVolatile() || store->isAtomic()) {
      continue;
    }
    std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
        frameSlot(store->getPointerOperand());
    if (!slot || slot->first != frame) {
      continue;
    }
    llvm::Value *value = store->getValueOperand();
    std::optional<AArch64RegisterRead> read = aarch64RegisterRead(value);
    if (!read) {
      continue;
    }
    if (read->Global != nullptr &&
        writtenGlobals.count(read->Global) != 0) {
      continue;
    }
    const uint64_t offset = slot->second;
    if (value->getType()->isIntegerTy(64) && read->Width == 64 &&
        read->BitOffset == 0) {
      int index = aarch64GpArgIndex(read->Name);
      if (index >= 0) {
        if (offset > frameSize || frameSize - offset < 8 ||
            saves.GpByIndex.count(index) != 0 ||
            saves.GpOffsets.count(offset) != 0) {
          return std::nullopt;
        }
        AArch64SaveStore save;
        save.Index = index;
        save.Offset = offset;
        save.Store = store;
        save.SourceValue = value;
        save.Source =
            llvm::dyn_cast<llvm::Instruction>(stripValueCasts(value));
        saves.GpByIndex.emplace(index, save);
        saves.GpOffsets.insert(offset);
        continue;
      }
    }
    if (value->getType()->isIntegerTy(128) && read->Width == 128 &&
        read->BitOffset == 0) {
      int index = aarch64FloatArgIndex(read->Name);
      if (index >= 0) {
        if (offset > frameSize || frameSize - offset < 16 ||
            saves.FloatByIndex.count(index) != 0 ||
            saves.FloatOffsets.count(offset) != 0) {
          return std::nullopt;
        }
        AArch64SaveStore save;
        save.Index = index;
        save.Offset = offset;
        save.Store = store;
        save.SourceValue = value;
        save.Source =
            llvm::dyn_cast<llvm::Instruction>(stripValueCasts(value));
        saves.FloatByIndex.emplace(index, save);
        saves.FloatOffsets.insert(offset);
      }
    }
  }
  return saves;
}

std::optional<std::vector<AArch64VaListWindow>> parseAArch64VaListBlock(
    llvm::BasicBlock &block, llvm::AllocaInst *frame, uint64_t vaListOffset) {
  std::vector<AArch64VaListWindow> windows;
  AArch64VaListWindow current;
  current.Block = &block;
  current.VaListOffset = vaListOffset;
  for (llvm::Instruction &inst : block) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
        frameSlot(store->getPointerOperand());
    if (!slot || slot->first != frame || slot->second < vaListOffset ||
        slot->second >= vaListOffset + AArch64VaListSize) {
      continue;
    }
    if (store->isVolatile() || store->isAtomic()) {
      return std::nullopt;
    }
    int fieldIndex = aarch64FieldIndex(slot->second - vaListOffset);
    if (fieldIndex < 0 || current.Fields[fieldIndex] != nullptr) {
      return std::nullopt;
    }
    current.Fields[fieldIndex] = store;
    current.OrderedFieldStores.push_back(store);
    bool complete = true;
    for (llvm::StoreInst *field : current.Fields) {
      if (field == nullptr) {
        complete = false;
        break;
      }
    }
    if (complete) {
      current.Anchor = current.OrderedFieldStores.back();
      windows.push_back(std::move(current));
      current = AArch64VaListWindow{};
      current.Block = &block;
      current.VaListOffset = vaListOffset;
    }
  }
  for (llvm::StoreInst *field : current.Fields) {
    if (field != nullptr) {
      return std::nullopt;
    }
  }
  if (windows.empty()) {
    return std::nullopt;
  }
  return windows;
}

struct AArch64SaveSegmentCandidate {
  uint64_t FixedIndex = 0;
  uint64_t Start = 0;
  uint64_t Top = 0;
  std::vector<AArch64SaveStore> Saves;
};

// tree-stdarg 收缩保存区后，保存区只包含实际会被读取的连续变参寄存器段；
// 这里枚举入口块中所有严格连续、地址递增的候选段，由调用方再与 __gr_top /
// __vr_top 精确匹配并拒绝歧义。
std::vector<AArch64SaveSegmentCandidate> findAArch64SaveSegmentCandidates(
    const std::map<int, AArch64SaveStore> &savesByIndex,
    uint64_t savedCount, uint64_t slotSize, uint64_t frameSize) {
  std::vector<AArch64SaveSegmentCandidate> candidates;
  if (savedCount == 0 || savedCount > 8 || savedCount * slotSize > frameSize) {
    return candidates;
  }
  for (uint64_t startIndex = 0; startIndex + savedCount <= 8; ++startIndex) {
    std::vector<AArch64SaveStore> saves;
    uint64_t baseOffset = 0;
    bool contiguous = true;
    for (uint64_t index = 0; index < savedCount; ++index) {
      auto found = savesByIndex.find(static_cast<int>(startIndex + index));
      if (found == savesByIndex.end()) {
        contiguous = false;
        break;
      }
      if (index == 0) {
        baseOffset = found->second.Offset;
      } else if (found->second.Offset != baseOffset + index * slotSize) {
        contiguous = false;
        break;
      }
      saves.push_back(found->second);
    }
    if (!contiguous) {
      continue;
    }
    if (baseOffset > frameSize ||
        savedCount * slotSize > frameSize - baseOffset) {
      continue;
    }
    AArch64SaveSegmentCandidate candidate;
    candidate.FixedIndex = startIndex;
    candidate.Start = baseOffset;
    candidate.Top = baseOffset + savedCount * slotSize;
    candidate.Saves = std::move(saves);
    candidates.push_back(std::move(candidate));
  }
  return candidates;
}

uint64_t aarch64AccessByteSize(llvm::Type *type,
                               const llvm::DataLayout &layout) {
  if (type == nullptr || !type->isSized()) {
    return 1;
  }
  llvm::TypeSize size = layout.getTypeStoreSize(type);
  if (size.isScalable()) {
    return 1;
  }
  uint64_t bytes = size.getFixedValue();
  return bytes == 0 ? 1 : bytes;
}

std::optional<AArch64FunctionPlan>
analyzeAArch64Function(llvm::Function &function) {
  llvm::Module *module = function.getParent();
  if (module == nullptr || function.isDeclaration() || function.empty()) {
    return std::nullopt;
  }
  std::optional<std::pair<llvm::AllocaInst *, uint64_t>> frameInfo =
      findAArch64Frame(function);
  if (!frameInfo) {
    return std::nullopt;
  }
  llvm::AllocaInst *frame = frameInfo->first;
  const uint64_t frameSize = frameInfo->second;
  llvm::GlobalVariable *sp = findNativeStackPointerGlobal(*module, "sp");
  if (sp == nullptr) {
    return std::nullopt;
  }
  NativeStackAddressAnalysis stackAddresses(function, sp, "sp");

  // 候选 va_list 窗口：同一块内 +24/+28 两个 i32 常量字段都满足 AAPCS64
  // 偏移范围，再在整块内严格按 5 字段分组（允许同块多次初始化）。
  std::map<llvm::BasicBlock *, std::map<uint64_t, std::vector<llvm::StoreInst *>>>
      blockI32Stores;
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &inst : block) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr || store->isVolatile() || store->isAtomic() ||
          !store->getValueOperand()->getType()->isIntegerTy(32) ||
          llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand()) ==
              nullptr) {
        continue;
      }
      std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
          frameSlot(store->getPointerOperand());
      if (!slot || slot->first != frame || slot->second >= frameSize) {
        continue;
      }
      blockI32Stores[&block][slot->second].push_back(store);
    }
  }
  std::vector<std::pair<llvm::BasicBlock *, uint64_t>> candidateKeys;
  std::set<std::pair<llvm::BasicBlock *, uint64_t>> seenKeys;
  for (llvm::BasicBlock &block : function) {
    auto blockIt = blockI32Stores.find(&block);
    if (blockIt == blockI32Stores.end()) {
      continue;
    }
    auto &byOffset = blockIt->second;
    for (auto &[offset, stores] : byOffset) {
      if (offset < 24) {
        continue;
      }
      uint64_t vaListOffset = offset - 24;
      if (vaListOffset > frameSize ||
          frameSize - vaListOffset < AArch64VaListSize) {
        continue;
      }
      auto vrIt = byOffset.find(vaListOffset + 28);
      if (vrIt == byOffset.end()) {
        continue;
      }
      bool hasGr = false;
      for (llvm::StoreInst *store : stores) {
        int64_t value =
            llvm::cast<llvm::ConstantInt>(store->getValueOperand())
                ->getSExtValue();
        if (value <= 0 && value >= -64 && value % 8 == 0) {
          hasGr = true;
          break;
        }
      }
      if (!hasGr) {
        continue;
      }
      bool hasVr = false;
      for (llvm::StoreInst *store : vrIt->second) {
        int64_t value =
            llvm::cast<llvm::ConstantInt>(store->getValueOperand())
                ->getSExtValue();
        if (value <= 0 && value >= -128 && value % 16 == 0) {
          hasVr = true;
          break;
        }
      }
      if (!hasVr) {
        continue;
      }
      if (seenKeys.insert({&block, vaListOffset}).second) {
        candidateKeys.emplace_back(&block, vaListOffset);
      }
    }
  }
  if (candidateKeys.empty()) {
    return std::nullopt;
  }

  std::vector<AArch64VaListWindow> windows;
  for (auto &[block, vaListOffset] : candidateKeys) {
    std::optional<std::vector<AArch64VaListWindow>> parsed =
        parseAArch64VaListBlock(*block, frame, vaListOffset);
    if (!parsed) {
      // 相邻的常量 i32 store 可能只是无关的局部栈清零；该候选不是
      // va_list 初始化时跳过它，而不是放弃整个函数。
      continue;
    }
    for (AArch64VaListWindow &window : *parsed) {
      windows.push_back(std::move(window));
    }
  }

  std::optional<uint64_t> savedGpCountValue;
  std::optional<uint64_t> savedFpCountValue;
  for (const AArch64VaListWindow &window : windows) {
    for (size_t index = 0; index < 3; ++index) {
      if (window.Fields[index] == nullptr ||
          !window.Fields[index]->getValueOperand()->getType()->isIntegerTy(
              64)) {
        return std::nullopt;
      }
    }
    auto *grConst =
        llvm::dyn_cast<llvm::ConstantInt>(window.Fields[3]->getValueOperand());
    auto *vrConst =
        llvm::dyn_cast<llvm::ConstantInt>(window.Fields[4]->getValueOperand());
    if (grConst == nullptr || vrConst == nullptr ||
        !window.Fields[3]->getValueOperand()->getType()->isIntegerTy(32) ||
        !window.Fields[4]->getValueOperand()->getType()->isIntegerTy(32)) {
      return std::nullopt;
    }
    int64_t grOffs = grConst->getSExtValue();
    int64_t vrOffs = vrConst->getSExtValue();
    if (grOffs > 0 || grOffs < -64 || grOffs % 8 != 0 || vrOffs > 0 ||
        vrOffs < -128 || vrOffs % 16 != 0) {
      return std::nullopt;
    }
    // __gr_offs / __vr_offs 只给出保存的寄存器数量；tree-stdarg 收缩后
    // 保存区可以是不以 x7/z7 结尾的连续变参前缀段，固定参数下标需从
    // 入口保存集合与 __gr_top/__vr_top 的精确匹配推导。
    uint64_t savedGpCount = static_cast<uint64_t>(-grOffs / 8);
    uint64_t savedFpCount = static_cast<uint64_t>(-vrOffs / 16);
    if (!savedGpCountValue.has_value()) {
      savedGpCountValue = savedGpCount;
      savedFpCountValue = savedFpCount;
    } else if (*savedGpCountValue != savedGpCount ||
               *savedFpCountValue != savedFpCount) {
      return std::nullopt;
    }
  }
  if (!savedGpCountValue.has_value()) {
    return std::nullopt;
  }

  std::optional<AArch64EntrySaves> entrySaves =
      collectAArch64EntrySaves(function, frame, frameSize);
  if (!entrySaves) {
    return std::nullopt;
  }

  std::vector<std::optional<NativeStackAddress>> windowGpTopAddresses;
  std::vector<std::optional<NativeStackAddress>> windowVrTopAddresses;
  for (const AArch64VaListWindow &window : windows) {
    windowGpTopAddresses.push_back(
        stackAddresses.addressForIntegerValue(
            window.Fields[1]->getValueOperand()));
    windowVrTopAddresses.push_back(
        stackAddresses.addressForIntegerValue(
            window.Fields[2]->getValueOperand()));
  }
  auto topMatchesAllWindows =
      [&](uint64_t top,
          const std::vector<std::optional<NativeStackAddress>> &addresses) {
        for (const std::optional<NativeStackAddress> &address : addresses) {
          if (!address) {
            return false;
          }
          bool ok =
              (address->Kind == NativeStackAddressKind::NativeFrame &&
               address->Base == frame &&
               address->Offset == static_cast<int64_t>(top)) ||
              (top == frameSize &&
               address->Kind == NativeStackAddressKind::EntryStackPointer &&
               address->Offset == 0);
          if (!ok) {
            return false;
          }
        }
        return true;
      };

  // GCC -O1 对只消费单个整型变参的条件块会把 va_start(-offs) +
  // va_arg(+offs) 折成 __gr_offs == 0 && __vr_offs == 0；只有入口确实
  // 存在一个能匹配 __gr_top 的单槽 GP 保存（如 x2/x7）时才进入折叠模式。
  // 8 个固定 GP 参 + 0 浮点变参的纯栈函数没有任何入口保存，必须保持
  // savedGpCount = 0 走普通纯栈路径。
  bool foldedSingleGpVaArgMode = false;
  if (*savedGpCountValue == 0 && *savedFpCountValue == 0) {
    if (entrySaves->GpByIndex.size() == 1 &&
        entrySaves->FloatByIndex.empty()) {
      std::vector<AArch64SaveSegmentCandidate> singleSlotCandidates =
          findAArch64SaveSegmentCandidates(entrySaves->GpByIndex, 1, 8,
                                           frameSize);
      for (const AArch64SaveSegmentCandidate &candidate :
           singleSlotCandidates) {
        if (topMatchesAllWindows(candidate.Top, windowGpTopAddresses)) {
          foldedSingleGpVaArgMode = true;
          break;
        }
      }
    }
    if (!foldedSingleGpVaArgMode &&
        (!entrySaves->GpByIndex.empty() ||
         !entrySaves->FloatByIndex.empty())) {
      return std::nullopt;
    }
  }
  const uint64_t savedGpCount =
      foldedSingleGpVaArgMode ? 1 : *savedGpCountValue;
  const uint64_t savedFpCount =
      foldedSingleGpVaArgMode ? 0 : *savedFpCountValue;

  AArch64FunctionPlan plan;
  plan.Function = &function;
  plan.Frame = frame;
  plan.FrameSize = frameSize;
  plan.VaListWindows = std::move(windows);

  const bool hasGpSaveArea = savedGpCount > 0;
  const bool hasFloatSaveArea = savedFpCount > 0;
  uint64_t fixedGp = 8;
  uint64_t fixedFp = 8;
  uint64_t gpTop = 0;
  uint64_t vrTop = 0;
  uint64_t gpStart = 0;
  uint64_t vrStart = 0;
  if (hasGpSaveArea) {
    std::vector<AArch64SaveSegmentCandidate> candidates =
        findAArch64SaveSegmentCandidates(entrySaves->GpByIndex, savedGpCount,
                                         8, frameSize);
    std::optional<AArch64SaveSegmentCandidate> matched;
    for (AArch64SaveSegmentCandidate &candidate : candidates) {
      if (!topMatchesAllWindows(candidate.Top, windowGpTopAddresses)) {
        continue;
      }
      if (matched.has_value()) {
        return std::nullopt;
      }
      matched = std::move(candidate);
    }
    if (!matched) {
      return std::nullopt;
    }
    fixedGp = matched->FixedIndex;
    gpStart = matched->Start;
    gpTop = matched->Top;
    plan.GpSaves = std::move(matched->Saves);
  }
  if (hasFloatSaveArea) {
    std::vector<AArch64SaveSegmentCandidate> candidates =
        findAArch64SaveSegmentCandidates(entrySaves->FloatByIndex,
                                         savedFpCount, 16, frameSize);
    std::optional<AArch64SaveSegmentCandidate> matched;
    for (AArch64SaveSegmentCandidate &candidate : candidates) {
      if (!topMatchesAllWindows(candidate.Top, windowVrTopAddresses)) {
        continue;
      }
      if (matched.has_value()) {
        return std::nullopt;
      }
      matched = std::move(candidate);
    }
    if (!matched) {
      return std::nullopt;
    }
    fixedFp = matched->FixedIndex;
    vrStart = matched->Start;
    vrTop = matched->Top;
    plan.FloatSaves = std::move(matched->Saves);
  } else {
    // tree-stdarg 静态证明不读取浮点变参时 __vr_offs=0 且不保存任何 VR，
    // __vr_top 不会被解引用，只需是同帧或栈地址。
    for (const std::optional<NativeStackAddress> &address :
         windowVrTopAddresses) {
      if (!address) {
        return std::nullopt;
      }
      bool vrOk =
          (address->Kind == NativeStackAddressKind::NativeFrame &&
           address->Base == frame) ||
          address->Kind == NativeStackAddressKind::EntryStackPointer;
      if (!vrOk) {
        return std::nullopt;
      }
    }
  }
  plan.Info.FixedGp = fixedGp;
  plan.Info.FixedFp = fixedFp;

  for (const AArch64VaListWindow &window : plan.VaListWindows) {
    std::optional<NativeStackAddress> stackAddress =
        stackAddresses.addressForIntegerValue(
            window.Fields[0]->getValueOperand());
    if (!stackAddress) {
      return std::nullopt;
    }
    bool stackOk =
        (stackAddress->Kind == NativeStackAddressKind::EntryStackPointer &&
         stackAddress->Offset >= 0) ||
        (stackAddress->Kind == NativeStackAddressKind::NativeFrame &&
         stackAddress->Base == frame &&
         stackAddress->Offset == static_cast<int64_t>(frameSize));
    if (!stackOk) {
      return std::nullopt;
    }
  }

  if (hasGpSaveArea && hasFloatSaveArea && gpStart < vrTop &&
      vrStart < gpTop) {
    return std::nullopt;
  }
  for (const AArch64VaListWindow &window : plan.VaListWindows) {
    uint64_t windowStart = window.VaListOffset;
    uint64_t windowEnd = windowStart + AArch64VaListSize;
    if (hasGpSaveArea && gpStart < windowEnd && windowStart < gpTop) {
      return std::nullopt;
    }
    if (hasFloatSaveArea && vrStart < windowEnd && windowStart < vrTop) {
      return std::nullopt;
    }
  }

  const llvm::DataLayout &layout = module->getDataLayout();
  auto resolvedFrameOffset =
      [&](llvm::Value *value) -> std::optional<uint64_t> {
    if (value == nullptr) {
      return std::nullopt;
    }
    if (value->getType()->isPointerTy()) {
      std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
          frameSlot(value);
      if (slot && slot->first == frame && slot->second < frameSize) {
        return slot->second;
      }
      std::optional<NativeStackAddress> address =
          stackAddresses.addressForPointer(value);
      if (address && address->Kind == NativeStackAddressKind::NativeFrame &&
          address->Base == frame && address->Offset >= 0 &&
          static_cast<uint64_t>(address->Offset) < frameSize) {
        return static_cast<uint64_t>(address->Offset);
      }
      return std::nullopt;
    }
    if (llvm::isa<llvm::IntegerType>(value->getType())) {
      std::optional<NativeStackAddress> address =
          stackAddresses.addressForIntegerValue(value);
      if (address && address->Kind == NativeStackAddressKind::NativeFrame &&
          address->Base == frame && address->Offset >= 0 &&
          static_cast<uint64_t>(address->Offset) < frameSize) {
        return static_cast<uint64_t>(address->Offset);
      }
    }
    return std::nullopt;
  };
  auto matchFoldedGrTopMinus8Pointer =
      [&](llvm::Value *pointer, AArch64VaListWindow &window,
          llvm::LoadInst *&grTopLoadOut) -> bool {
    grTopLoadOut = nullptr;
    if (pointer == nullptr) {
      return false;
    }
    const uint64_t vaListOffset = window.VaListOffset;
    pointer = pointer->stripPointerCasts();
    auto isGrTopLoad = [&](llvm::Value *value) -> llvm::LoadInst * {
      auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
      if (load == nullptr || load->isVolatile() || load->isAtomic() ||
          !load->getType()->isIntegerTy(64)) {
        return nullptr;
      }
      std::optional<uint64_t> offset =
          resolvedFrameOffset(load->getPointerOperand());
      if (!offset || *offset != vaListOffset + 8) {
        return nullptr;
      }
      if (load->getParent() != window.Block ||
          window.Fields[1] == nullptr ||
          !window.Fields[1]->comesBefore(load)) {
        return nullptr;
      }
      return load;
    };
    auto matchMinusEightValue =
        [&](llvm::Value *value, llvm::Instruction *expectedUser,
            std::vector<llvm::StoreInst *> &deadStores) -> llvm::LoadInst * {
      auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value);
      if (binary == nullptr || !binary->getType()->isIntegerTy(64)) {
        return nullptr;
      }
      llvm::Value *base = nullptr;
      if (binary->getOpcode() == llvm::Instruction::Sub) {
        auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (constant == nullptr || constant->getSExtValue() != 8) {
          return nullptr;
        }
        base = binary->getOperand(0);
      } else if (binary->getOpcode() == llvm::Instruction::Add) {
        auto *lhs = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
        auto *rhs = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (rhs != nullptr && rhs->getSExtValue() == -8) {
          base = binary->getOperand(0);
        } else if (lhs != nullptr && lhs->getSExtValue() == -8) {
          base = binary->getOperand(1);
        } else {
          return nullptr;
        }
      } else {
        return nullptr;
      }
      llvm::LoadInst *load = isGrTopLoad(base);
      if (load == nullptr || !load->hasOneUse() ||
          load->user_back() != binary) {
        return nullptr;
      }
      bool sawExpectedUser = false;
      for (llvm::User *user : binary->users()) {
        if (user == expectedUser) {
          if (sawExpectedUser) {
            return nullptr;
          }
          sawExpectedUser = true;
          continue;
        }
        auto *regStore = llvm::dyn_cast<llvm::StoreInst>(user);
        if (regStore == nullptr ||
            !isDeadFoldedAddressRegisterStore(regStore, binary)) {
          return nullptr;
        }
        deadStores.push_back(regStore);
      }
      if (!sawExpectedUser) {
        return nullptr;
      }
      return load;
    };
    if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(pointer)) {
      if (!intToPtr->hasOneUse()) {
        return false;
      }
      std::vector<llvm::StoreInst *> deadStores;
      llvm::LoadInst *load = matchMinusEightValue(
          intToPtr->getOperand(0), intToPtr, deadStores);
      if (load == nullptr) {
        return false;
      }
      for (llvm::StoreInst *regStore : deadStores) {
        if (std::find(window.DeadFoldedAddressRegisterStores.begin(),
                      window.DeadFoldedAddressRegisterStores.end(),
                      regStore) ==
            window.DeadFoldedAddressRegisterStores.end()) {
          window.DeadFoldedAddressRegisterStores.push_back(regStore);
        }
      }
      grTopLoadOut = load;
      return true;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer)) {
      llvm::APInt byteOffset(
          layout.getIndexSizeInBits(gep->getPointerAddressSpace()), 0);
      if (!gep->accumulateConstantOffset(layout, byteOffset) ||
          byteOffset.getSExtValue() != -8) {
        return false;
      }
      llvm::Value *base = gep->getPointerOperand()->stripPointerCasts();
      auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(base);
      if (intToPtr == nullptr) {
        return false;
      }
      llvm::LoadInst *load = isGrTopLoad(intToPtr->getOperand(0));
      if (load == nullptr || !load->hasOneUse() ||
          load->user_back() != intToPtr || !intToPtr->hasOneUse() ||
          !gep->hasOneUse()) {
        return false;
      }
      grTopLoadOut = load;
      return true;
    }
    return false;
  };
  auto isFoldedGrTopMinus8PointerForAnyWindow =
      [&](llvm::Value *pointer) -> bool {
    if (pointer == nullptr) {
      return false;
    }
    pointer = pointer->stripPointerCasts();
    auto matchesGrTopLoadForAnyWindow = [&](llvm::Value *value) -> bool {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(value);
      if (load == nullptr || load->isVolatile() || load->isAtomic() ||
          !load->getType()->isIntegerTy(64)) {
        return false;
      }
      std::optional<uint64_t> offset =
          resolvedFrameOffset(load->getPointerOperand());
      if (!offset) {
        return false;
      }
      for (const AArch64VaListWindow &window : plan.VaListWindows) {
        if (*offset == window.VaListOffset + 8) {
          return true;
        }
      }
      return false;
    };
    llvm::Value *integer = nullptr;
    if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(pointer)) {
      integer = intToPtr->getOperand(0);
    } else if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer)) {
      llvm::APInt byteOffset(
          layout.getIndexSizeInBits(gep->getPointerAddressSpace()), 0);
      if (!gep->accumulateConstantOffset(layout, byteOffset) ||
          byteOffset.getSExtValue() != -8) {
        return false;
      }
      llvm::Value *base = gep->getPointerOperand()->stripPointerCasts();
      auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(base);
      if (intToPtr == nullptr) {
        return false;
      }
      return matchesGrTopLoadForAnyWindow(intToPtr->getOperand(0));
    } else {
      return false;
    }
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(integer);
    if (binary == nullptr || !binary->getType()->isIntegerTy(64)) {
      return false;
    }
    llvm::Value *base = nullptr;
    if (binary->getOpcode() == llvm::Instruction::Sub) {
      auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (constant == nullptr || constant->getSExtValue() != 8) {
        return false;
      }
      base = binary->getOperand(0);
    } else if (binary->getOpcode() == llvm::Instruction::Add) {
      auto *lhs = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
      auto *rhs = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (rhs != nullptr && rhs->getSExtValue() == -8) {
        base = binary->getOperand(0);
      } else if (lhs != nullptr && lhs->getSExtValue() == -8) {
        base = binary->getOperand(1);
      } else {
        return false;
      }
    } else {
      return false;
    }
    return matchesGrTopLoadForAnyWindow(base);
  };

  std::set<llvm::LoadInst *> foldedSingleGpVaArgLoads;
  if (foldedSingleGpVaArgMode) {
    if (!hasGpSaveArea || gpTop - gpStart != 8) {
      return std::nullopt;
    }
    std::set<llvm::LoadInst *> allowedGrTopLoads;
    std::set<llvm::LoadInst *> claimedFoldedLoads;
    for (AArch64VaListWindow &window : plan.VaListWindows) {
      if (window.Block == nullptr || window.Anchor == nullptr ||
          window.Anchor->getParent() != window.Block) {
        return std::nullopt;
      }
      llvm::LoadInst *matchedLoad = nullptr;
      llvm::LoadInst *matchedGrTopLoad = nullptr;
      auto it = window.Anchor->getIterator();
      for (++it; it != window.Block->end(); ++it) {
        auto *load = llvm::dyn_cast<llvm::LoadInst>(&*it);
        if (load == nullptr || load->isVolatile() || load->isAtomic()) {
          continue;
        }
        auto *integerType = llvm::dyn_cast<llvm::IntegerType>(load->getType());
        if (integerType == nullptr) {
          continue;
        }
        unsigned width = integerType->getBitWidth();
        if (width != 8 && width != 16 && width != 32 && width != 64) {
          continue;
        }
        uint64_t accessSize = aarch64AccessByteSize(load->getType(), layout);
        if (accessSize == 0 || gpStart + accessSize > gpTop) {
          continue;
        }
        bool addressMatches = false;
        llvm::LoadInst *grTopLoad = nullptr;
        std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
            frameSlot(load->getPointerOperand());
        if (slot && slot->first == frame && slot->second == gpStart) {
          addressMatches = true;
        } else {
          std::optional<NativeStackAddress> address =
              stackAddresses.addressForPointer(load->getPointerOperand());
          if (address &&
              address->Kind == NativeStackAddressKind::NativeFrame &&
              address->Base == frame &&
              address->Offset == static_cast<int64_t>(gpStart)) {
            addressMatches = true;
          } else if (matchFoldedGrTopMinus8Pointer(
                         load->getPointerOperand(), window,
                         grTopLoad)) {
            addressMatches = true;
          }
        }
        if (!addressMatches) {
          continue;
        }
        if (matchedLoad != nullptr) {
          return std::nullopt;
        }
        matchedLoad = load;
        matchedGrTopLoad = grTopLoad;
      }
      if (matchedLoad == nullptr ||
          !claimedFoldedLoads.insert(matchedLoad).second) {
        return std::nullopt;
      }
      window.FoldedSingleGpVaArgLoad = matchedLoad;
      foldedSingleGpVaArgLoads.insert(matchedLoad);
      if (matchedGrTopLoad != nullptr) {
        allowedGrTopLoads.insert(matchedGrTopLoad);
      }
    }

    std::set<llvm::StoreInst *> allowedFieldStores;
    for (const AArch64VaListWindow &window : plan.VaListWindows) {
      for (llvm::StoreInst *field : window.OrderedFieldStores) {
        if (field != nullptr) {
          allowedFieldStores.insert(field);
        }
      }
    }
    auto overlapsVaListRegion = [&](uint64_t offset, uint64_t size) {
      for (const AArch64VaListWindow &window : plan.VaListWindows) {
        uint64_t start = window.VaListOffset;
        uint64_t end = start + AArch64VaListSize;
        if (offset < end && start < offset + size) {
          return true;
        }
      }
      return false;
    };
    auto isInVaListRegion = [&](uint64_t offset) {
      for (const AArch64VaListWindow &window : plan.VaListWindows) {
        uint64_t start = window.VaListOffset;
        uint64_t end = start + AArch64VaListSize;
        if (offset >= start && offset < end) {
          return true;
        }
      }
      return false;
    };

    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        std::optional<uint64_t> offset =
            resolvedFrameOffset(load->getPointerOperand());
        if (!offset) {
          continue;
        }
        uint64_t size = aarch64AccessByteSize(load->getType(), layout);
        if (overlapsVaListRegion(*offset, size) &&
            allowedGrTopLoads.count(load) == 0) {
          return std::nullopt;
        }
      } else if (auto *store =
                     llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
        std::optional<uint64_t> offset =
            resolvedFrameOffset(store->getPointerOperand());
        if (!offset) {
          continue;
        }
        uint64_t size = aarch64AccessByteSize(
            store->getValueOperand()->getType(), layout);
        if (overlapsVaListRegion(*offset, size)) {
          if (allowedFieldStores.count(store) == 0) {
            return std::nullopt;
          }
        } else {
          std::optional<uint64_t> valueOffset =
              resolvedFrameOffset(store->getValueOperand());
          if (valueOffset && isInVaListRegion(*valueOffset)) {
            return std::nullopt;
          }
        }
      } else if (auto *vaArg = llvm::dyn_cast<llvm::VAArgInst>(&instruction)) {
        std::optional<uint64_t> offset =
            resolvedFrameOffset(vaArg->getPointerOperand());
        if (offset && isInVaListRegion(*offset)) {
          return std::nullopt;
        }
      } else if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        for (llvm::Value *argument : call->args()) {
          std::optional<uint64_t> offset = resolvedFrameOffset(argument);
          if (offset && isInVaListRegion(*offset)) {
            return std::nullopt;
          }
        }
      } else if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&instruction)) {
        if (llvm::Value *value = ret->getReturnValue()) {
          std::optional<uint64_t> offset = resolvedFrameOffset(value);
          if (offset && isInVaListRegion(*offset)) {
            return std::nullopt;
          }
        }
      }
    }

    // 除匹配的单 GP fold load 及其 __gr_top 地址计算外，va_list 区域不允许
    // 任何其他读取、写入或地址逃逸（例如后续 va_arg / 传给 vprintf）。
    std::set<llvm::Value *> taintedAddresses;
    std::vector<llvm::Value *> taintWorklist;
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (&instruction == frame) {
        continue;
      }
      std::optional<uint64_t> offset = resolvedFrameOffset(&instruction);
      if (offset && isInVaListRegion(*offset) &&
          taintedAddresses.insert(&instruction).second) {
        taintWorklist.push_back(&instruction);
      }
    }
    while (!taintWorklist.empty()) {
      llvm::Value *value = taintWorklist.back();
      taintWorklist.pop_back();
      for (llvm::User *user : value->users()) {
        auto *instruction = llvm::dyn_cast<llvm::Instruction>(user);
        if (instruction == nullptr) {
          return std::nullopt;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(instruction)) {
          if (value == store->getPointerOperand()) {
            if (allowedFieldStores.count(store) == 0) {
              return std::nullopt;
            }
            continue;
          }
          if (allowedFieldStores.count(store) != 0 &&
              resolvedFrameOffset(store->getPointerOperand()).has_value()) {
            continue;
          }
          return std::nullopt;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(instruction)) {
          if (value == load->getPointerOperand() &&
              allowedGrTopLoads.count(load) != 0) {
            continue;
          }
          return std::nullopt;
        }
        if (llvm::isa<llvm::GetElementPtrInst>(instruction) ||
            llvm::isa<llvm::CastInst>(instruction) ||
            llvm::isa<llvm::BinaryOperator>(instruction) ||
            llvm::isa<llvm::PHINode>(instruction) ||
            llvm::isa<llvm::SelectInst>(instruction) ||
            llvm::isa<llvm::FreezeInst>(instruction)) {
          if (taintedAddresses.insert(instruction).second) {
            taintWorklist.push_back(instruction);
          }
          continue;
        }
        return std::nullopt;
      }
    }
  }

  // Soundness 护栏：保存区偏移上的直接静态 load 可能是手写读保存区，
  // 保守跳过整个函数；va_list 自身访问不在保存区内（上面已检查不重叠）。
  // GCC -O1 单 GP 折叠形态只放行前面已登记的 FoldedSingleGpVaArgLoad。
  std::set<llvm::StoreInst *> entrySaveStoreSet;
  for (const AArch64SaveStore &save : plan.GpSaves) {
    if (save.Store != nullptr) {
      entrySaveStoreSet.insert(save.Store);
    }
  }
  for (const AArch64SaveStore &save : plan.FloatSaves) {
    if (save.Store != nullptr) {
      entrySaveStoreSet.insert(save.Store);
    }
  }
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load != nullptr) {
      std::optional<uint64_t> loadStart;
      std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
          frameSlot(load->getPointerOperand());
      if (slot && slot->first == frame && slot->second < frameSize) {
        loadStart = slot->second;
      } else {
        std::optional<NativeStackAddress> address =
            stackAddresses.addressForPointer(load->getPointerOperand());
        if (address && address->Kind == NativeStackAddressKind::NativeFrame &&
            address->Base == frame && address->Offset >= 0 &&
            static_cast<uint64_t>(address->Offset) < frameSize) {
          loadStart = static_cast<uint64_t>(address->Offset);
        }
      }
      if (foldedSingleGpVaArgMode &&
          foldedSingleGpVaArgLoads.count(load) == 0 &&
          isFoldedGrTopMinus8PointerForAnyWindow(load->getPointerOperand())) {
        return std::nullopt;
      }
      if (!loadStart.has_value()) {
        continue;
      }
      uint64_t loadEnd =
          *loadStart + aarch64AccessByteSize(load->getType(), layout);
      bool overlaps =
          (hasGpSaveArea && *loadStart < gpTop && gpStart < loadEnd) ||
          (hasFloatSaveArea && *loadStart < vrTop && vrStart < loadEnd);
      if (overlaps) {
        if (foldedSingleGpVaArgMode &&
            foldedSingleGpVaArgLoads.count(load) != 0) {
          continue;
        }
        return std::nullopt;
      }
      continue;
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr || entrySaveStoreSet.count(store) != 0) {
      continue;
    }
    std::optional<uint64_t> storeStart;
    std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
        frameSlot(store->getPointerOperand());
    if (slot && slot->first == frame && slot->second < frameSize) {
      storeStart = slot->second;
    } else {
      std::optional<NativeStackAddress> address =
          stackAddresses.addressForPointer(store->getPointerOperand());
      if (address && address->Kind == NativeStackAddressKind::NativeFrame &&
          address->Base == frame && address->Offset >= 0 &&
          static_cast<uint64_t>(address->Offset) < frameSize) {
        storeStart = static_cast<uint64_t>(address->Offset);
      }
    }
    if (!storeStart.has_value()) {
      continue;
    }
    uint64_t storeEnd =
        *storeStart +
        aarch64AccessByteSize(store->getValueOperand()->getType(), layout);
    bool overlaps =
        (hasGpSaveArea && *storeStart < gpTop && gpStart < storeEnd) ||
        (hasFloatSaveArea && *storeStart < vrTop && vrStart < storeEnd);
    if (overlaps) {
      return std::nullopt;
    }
  }

  plan.Info.SaveAreaOffset =
      !plan.GpSaves.empty()
          ? plan.GpSaves.front().Offset
          : (!plan.FloatSaves.empty() ? plan.FloatSaves.front().Offset : 0);
  plan.Info.VaListOffset = plan.VaListWindows.front().VaListOffset;
  std::string saved;
  for (const AArch64SaveStore &save : plan.GpSaves) {
    if (!saved.empty()) {
      saved += ",";
    }
    saved += AArch64GpArgOrder[static_cast<size_t>(save.Index)].str();
  }
  for (const AArch64SaveStore &save : plan.FloatSaves) {
    if (!saved.empty()) {
      saved += ",";
    }
    saved += AArch64FloatArgOrder[static_cast<size_t>(save.Index)].str();
  }
  plan.Info.SavedRegisters = std::move(saved);
  return plan;
}

void attachAArch64VarArgMetadata(llvm::Function &function,
                                 const NativeVarArgInfo &info) {
  llvm::LLVMContext &context = function.getContext();
  std::vector<llvm::Metadata *> fields{
      llvm::MDString::get(context,
                          "fixed_gp=" + std::to_string(info.FixedGp)),
      llvm::MDString::get(context,
                          "fixed_fp=" + std::to_string(info.FixedFp)),
      llvm::MDString::get(
          context, "save_area=" + std::to_string(info.SaveAreaOffset)),
      llvm::MDString::get(context,
                          "va_list=" + std::to_string(info.VaListOffset)),
      llvm::MDString::get(context, "saved=" + info.SavedRegisters),
      llvm::MDString::get(context, "source=aarch64_aapcs64_pattern"),
  };
  function.setMetadata(VarArgMetadataName, llvm::MDNode::get(context, fields));
}

void applyAArch64Plan(AArch64FunctionPlan &plan,
                      NativeVarArgRewriteSummary &summary) {
  llvm::Function &function = *plan.Function;
  llvm::Module *module = function.getParent();
  llvm::LLVMContext &context = function.getContext();

  // 1) 删除 GP/VR 保存 store 与只喂给它们的寄存器读链。
  auto eraseSave = [&](const AArch64SaveStore &save) {
    if (save.Store == nullptr || save.Store->getParent() == nullptr) {
      return;
    }
    llvm::Value *pointer = save.Store->getPointerOperand();
    llvm::Value *sourceValue = save.SourceValue;
    llvm::Instruction *sourceInst = save.Source;
    save.Store->eraseFromParent();
    ++summary.RegisterSavesRemoved;
    if (sourceValue != nullptr &&
        !llvm::isa<llvm::CallBase>(sourceValue)) {
      eraseDeadValueChain(sourceValue);
    } else if (sourceInst != nullptr) {
      eraseIfDead(sourceInst);
    }
    eraseDeadValueChain(pointer);
  };
  for (const AArch64SaveStore &save : plan.GpSaves) {
    eraseSave(save);
  }
  for (const AArch64SaveStore &save : plan.FloatSaves) {
    eraseSave(save);
  }

  // 2) 每个 va_list 初始化窗口：插 llvm.va_start，删 5 条字段 store，
  //    并清掉 +0/+8/+16 对应的死中转寄存器 store 和死值链。
  llvm::Function *vaStart = llvm::Intrinsic::getOrInsertDeclaration(
      module, llvm::Intrinsic::vastart,
      {llvm::PointerType::get(context, 0)});
  for (AArch64VaListWindow &window : plan.VaListWindows) {
    if (window.OrderedFieldStores.empty() || window.Fields[0] == nullptr) {
      continue;
    }
    llvm::IRBuilder<> builder(window.OrderedFieldStores.front());
    llvm::Value *vaListPointer =
        window.VaListOffset == 0
            ? static_cast<llvm::Value *>(plan.Frame)
            : builder.CreateInBoundsGEP(
                  llvm::Type::getInt8Ty(context), plan.Frame,
                  llvm::ConstantInt::get(llvm::Type::getInt64Ty(context),
                                         window.VaListOffset),
                  "va_list.ptr");
    builder.CreateCall(vaStart, {vaListPointer});
    ++summary.VaStartCallsInserted;

    if (window.FoldedSingleGpVaArgLoad != nullptr &&
        window.FoldedSingleGpVaArgLoad->getParent() != nullptr) {
      llvm::LoadInst *foldedLoad = window.FoldedSingleGpVaArgLoad;
      llvm::Value *foldedAddress = foldedLoad->getPointerOperand();
      llvm::IRBuilder<> argBuilder(foldedLoad);
      llvm::Value *vaArg =
          argBuilder.CreateVAArg(vaListPointer, foldedLoad->getType());
      foldedLoad->replaceAllUsesWith(vaArg);
      foldedLoad->eraseFromParent();
      window.FoldedSingleGpVaArgLoad = nullptr;
      for (llvm::StoreInst *regStore :
           window.DeadFoldedAddressRegisterStores) {
        if (regStore != nullptr && regStore->getParent() != nullptr) {
          regStore->eraseFromParent();
        }
      }
      window.DeadFoldedAddressRegisterStores.clear();
      eraseDeadValueChain(foldedAddress);
    }

    std::set<llvm::Value *> seenDeadValues;
    std::vector<std::pair<llvm::BasicBlock *, llvm::Value *>> deadValues;
    for (size_t index = 0; index < 3; ++index) {
      llvm::StoreInst *field = window.Fields[index];
      llvm::Value *value = field->getValueOperand();
      if (llvm::isa<llvm::Constant>(value) ||
          !seenDeadValues.insert(value).second) {
        continue;
      }
      deadValues.emplace_back(field->getParent(), value);
    }
    for (llvm::StoreInst *field : window.OrderedFieldStores) {
      if (field != nullptr && field->getParent() != nullptr) {
        field->eraseFromParent();
        ++summary.VaListFieldStoresRemoved;
      }
    }
    for (auto &[block, value] : deadValues) {
      eraseDeadOverflowScratchRegStores(block, value);
      eraseDeadValueChain(value);
    }
  }

  attachAArch64VarArgMetadata(function, plan.Info);
  ++summary.FunctionsRewritten;
  summary.RewrittenFunctions.push_back(function.getName().str());
}

} // namespace

bool isPreFrameSysVVarArgFunction(
    llvm::Function &function,
    const NativeStackAddressAnalysis &addresses) {
  return detectPreFrameSysVVarArg(function, addresses);
}

bool isNativeVarArgFunction(const llvm::Function &function) {
  return function.getMetadata(VarArgMetadataName) != nullptr;
}

std::optional<NativeVarArgInfo> nativeVarArgInfo(const llvm::Function &function) {
  llvm::MDNode *node = function.getMetadata(VarArgMetadataName);
  if (node == nullptr) {
    return std::nullopt;
  }
  NativeVarArgInfo info;
  for (const llvm::MDOperand &operand : node->operands()) {
    auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
    if (text == nullptr) {
      continue;
    }
    llvm::StringRef value = text->getString();
    if (value.consume_front("fixed_gp=")) {
      info.FixedGp = std::stoull(value.str());
    } else if (value.consume_front("fixed_fp=")) {
      info.FixedFp = std::stoull(value.str());
    } else if (value.consume_front("save_area=")) {
      info.SaveAreaOffset = std::stoull(value.str());
    } else if (value.consume_front("va_list=")) {
      info.VaListOffset = std::stoull(value.str());
    } else if (value.consume_front("saved=")) {
      info.SavedRegisters = value.str();
    }
  }
  return info;
}

NativeVarArgRewriteSummary
runNativeVarArgRewrite(llvm::Module &module,
                       const NativeVarArgRewriteOptions &options) {
  NativeVarArgRewriteSummary summary;
  std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module);
  if (!abi || (!isX86_64SysVAbi(*abi) && !isX86_64Win64Abi(*abi) &&
               !isAArch64Abi(*abi))) {
    return summary;
  }
  const bool isWin64 = isX86_64Win64Abi(*abi);
  const bool isAArch64 = isAArch64Abi(*abi);
  for (llvm::Function &function : module) {
    if (function.isDeclaration() ||
        function.getName().starts_with("notdec.") ||
        function.getName().starts_with("llvm.")) {
      continue;
    }
    ++summary.FunctionsSeen;
    if (isWin64) {
      std::optional<Win64FunctionPlan> plan = analyzeWin64Function(function);
      if (!plan.has_value()) {
        continue;
      }
      ++summary.FunctionsDetected;
      summary.DetectedFunctions.push_back(function.getName().str());
      if (!options.RewriteVarArgs) {
        if (options.AttachMetadata) {
          attachWin64VarArgMetadata(function, plan->Info);
        }
        continue;
      }
      applyWin64Plan(*plan, summary);
      continue;
    }
    if (isAArch64) {
      std::optional<AArch64FunctionPlan> plan =
          analyzeAArch64Function(function);
      if (!plan.has_value()) {
        continue;
      }
      ++summary.FunctionsDetected;
      summary.DetectedFunctions.push_back(function.getName().str());
      if (!options.RewriteVarArgs) {
        if (options.AttachMetadata) {
          attachAArch64VarArgMetadata(function, plan->Info);
        }
        continue;
      }
      applyAArch64Plan(*plan, summary);
      continue;
    }
    std::optional<FunctionPlan> plan = analyzeFunction(function);
    if (!plan.has_value()) {
      continue;
    }
    ++summary.FunctionsDetected;
    summary.DetectedFunctions.push_back(function.getName().str());
    if (!options.RewriteVarArgs) {
      if (options.AttachMetadata) {
        llvm::LLVMContext &context = function.getContext();
        std::vector<llvm::Metadata *> fields{
            llvm::MDString::get(
                context, "fixed_gp=" + std::to_string(plan->Info.FixedGp)),
            llvm::MDString::get(
                context, "fixed_fp=" + std::to_string(plan->Info.FixedFp)),
            llvm::MDString::get(
                context,
                "save_area=" + std::to_string(plan->Info.SaveAreaOffset)),
            llvm::MDString::get(
                context, "va_list=" + std::to_string(plan->Info.VaListOffset)),
            llvm::MDString::get(context, "saved=" + plan->Info.SavedRegisters),
            llvm::MDString::get(context, "source=x86_64_sysv_pattern"),
        };
        function.setMetadata(VarArgMetadataName,
                             llvm::MDNode::get(context, fields));
      }
      continue;
    }
    applyPlan(*plan, summary);
  }
  return summary;
}

void printNativeVarArgRewriteSummary(const NativeVarArgRewriteSummary &summary,
                                     llvm::raw_ostream &os) {
  os << "Native vararg rewrite: functions=" << summary.FunctionsSeen
     << " detected=" << summary.FunctionsDetected
     << " rewritten=" << summary.FunctionsRewritten
     << " register_saves_removed=" << summary.RegisterSavesRemoved
     << " va_list_fields_removed=" << summary.VaListFieldStoresRemoved
     << " va_start_inserted=" << summary.VaStartCallsInserted;
  if (!summary.DetectedFunctions.empty()) {
    os << " [";
    for (size_t index = 0; index < summary.DetectedFunctions.size(); ++index) {
      if (index != 0) {
        os << ",";
      }
      os << summary.DetectedFunctions[index];
    }
    os << "]";
  }
  os << "\n";
}

// ---------------------------------------------------------------------------
// Stage 2：把"自己取变参"的手写菱形折成 va_arg 指令。
//
// 模式来自编译器自己的 lowering（LLVM X86ISelLowering.cpp:26261 LowerVAARG）：
//   %off  = load i32, ptr %ap+0(GP) / +4(FP)
//   %cmp  = icmp ult i32 %off, 48(GP) / 176(FP)
//   br %cmp, %reg, %stack
//   reg:   %base = load ptr, ptr %ap+16
//          %p    = gep i8 %base, %off
//          %next = add i32 %off, 8(GP) / 16(FP)
//          store %next, ptr %ap+0 / +4
//          %v1   = load T, ptr %p
//   stack: %q = load ptr, ptr %ap+8
//          %q2 = gep i8 %q, 8 / 16
//          store %q2, ptr %ap+8
//          %v2 = load T, ptr %q2
//   join:  %v = phi [%v1,%reg], [%v2,%stack]
// 折成 join 之前的 "%v = va_arg ptr %ap, T"。
//
// 这是纯局部变换：va_arg 在后端会重新展开成同一个菱形，机器码不变，只是 IR
// 回到 C 形态。匹配要求"要么整块命中、要么整块放弃"（绝不半改），
// 因为错误的半折会让 gp_offset/fp_offset 的推进和手工代码对不上。
// ---------------------------------------------------------------------------
namespace {

struct FieldRef {
  llvm::Value *Base = nullptr;
  uint64_t Offset = 0;
};

// 把字段指针解析成 (基址, 常量偏移)：ap+0/+4/+8/+16 这种形态。
std::optional<FieldRef> fieldRef(llvm::Value *pointer) {
  pointer = pointer->stripPointerCasts();
  if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer)) {
    if (gep->getNumOperands() == 2) {
      auto *index = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
      if (index != nullptr) {
        return FieldRef{gep->getPointerOperand()->stripPointerCasts(),
                        index->getZExtValue()};
      }
    }
    return std::nullopt;
  }
  return FieldRef{pointer, 0};
}

struct ManualVaArg {
  llvm::BranchInst *Branch = nullptr;
  llvm::BasicBlock *Reg = nullptr;
  llvm::BasicBlock *Stack = nullptr;
  llvm::BasicBlock *Join = nullptr;
  llvm::PHINode *Phi = nullptr;
  llvm::Value *VaList = nullptr;
  llvm::Type *ValueType = nullptr;
  uint64_t FieldOffset = 0;
  uint64_t Stride = 0;
};

// 匹配上限常量：48 → GP（字段 +0，步长 8）；176 → FP（字段 +4，步长 16）。
bool vaArgLimits(uint64_t limit, uint64_t &stride, uint64_t &fieldOffset) {
  if (limit == GpSaveAreaSize) {
    stride = 8;
    fieldOffset = 0;
    return true;
  }
  if (limit == FpOffsetBase + FpSaveAreaSize) {
    stride = 16;
    fieldOffset = 4;
    return true;
  }
  return false;
}

// 一个分支块里，除 terminator 外只允许这些"已知用途"的指令，其余一律放弃。
std::optional<llvm::LoadInst *>
matchVaArgRegBlock(llvm::BasicBlock &block, llvm::BasicBlock &join,
                   const FieldRef &field, llvm::Value &offValue,
                   uint64_t stride, llvm::PHINode *&phi, llvm::Type *&valueType,
                   std::set<llvm::Instruction *> &matched) {
  auto *term = llvm::dyn_cast<llvm::BranchInst>(block.getTerminator());
  if (term == nullptr || term->isConditional() ||
      term->getSuccessor(0) != &join) {
    return std::nullopt;
  }
  llvm::LoadInst *baseLoad = nullptr;
  llvm::LoadInst *valueLoad = nullptr;
  llvm::LoadInst *offsetLoad = nullptr;
  llvm::Instruction *bumpAdd = nullptr;
  llvm::StoreInst *bumpStore = nullptr;
  for (llvm::Instruction &inst : block) {
    if (inst.isTerminator()) {
      continue;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (baseLoad == nullptr) {
        std::optional<FieldRef> ref = fieldRef(load->getPointerOperand());
        // reg_save_area 在 va_list 的绝对偏移 +16（不是 field+16）。
        if (ref && ref->Base == field.Base && ref->Offset == 16 &&
            load->getType()->isPointerTy()) {
          baseLoad = load;
          continue;
        }
      }
      if (valueLoad == nullptr) {
        valueLoad = load;
        continue;
      }
      return std::nullopt;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      std::optional<FieldRef> ref = fieldRef(store->getPointerOperand());
      if (bumpStore != nullptr || !ref || ref->Base != field.Base ||
          ref->Offset != field.Offset) {
        return std::nullopt;
      }
      bumpStore = store;
      continue;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst)) {
      // 地址计算用的 GEP；块里所有非终结指令最后都要在 matched 里。
      matched.insert(gep);
      continue;
    }
    if (llvm::isa<llvm::CastInst>(&inst) ||
        llvm::isa<llvm::BinaryOperator>(&inst)) {
      matched.insert(&inst);
      continue;
    }
    return std::nullopt;
  }
  if (baseLoad == nullptr || valueLoad == nullptr || bumpStore == nullptr) {
    return std::nullopt;
  }
  // bump：store (off + stride) 到 gp_offset/fp_offset 字段。
  llvm::Value *off = stripValueCasts(&offValue);
  bumpAdd = llvm::dyn_cast<llvm::Instruction>(stripValueCasts(bumpStore->getValueOperand()));
  if (bumpAdd == nullptr) {
    return std::nullopt;
  }
  if (auto *add = llvm::dyn_cast<llvm::BinaryOperator>(bumpAdd)) {
    auto *lhs = stripValueCasts(add->getOperand(0));
    auto *rhs = llvm::dyn_cast<llvm::ConstantInt>(add->getOperand(1));
    if (lhs != off || rhs == nullptr || rhs->getZExtValue() != stride) {
      return std::nullopt;
    }
  } else {
    return std::nullopt;
  }
  // 取值地址：from baseLoad，索引是 off 本身（或它的 zext）。
  auto *addrGep =
      llvm::dyn_cast<llvm::GetElementPtrInst>(valueLoad->getPointerOperand());
  if (addrGep == nullptr || addrGep->getNumOperands() != 2 ||
      addrGep->getPointerOperand()->stripPointerCasts() != baseLoad) {
    return std::nullopt;
  }
  llvm::Value *index = stripValueCasts(addrGep->getOperand(1));
  if (index != off) {
    return std::nullopt;
  }
  // phi 必须只由这一对 load 组成。
  for (llvm::User *user : valueLoad->users()) {
    if (user != phi) {
      return std::nullopt;
    }
  }
  valueType = valueLoad->getType();
  matched.insert(baseLoad);
  matched.insert(valueLoad);
  matched.insert(bumpStore);
  matched.insert(bumpAdd);
  matched.insert(addrGep);
  return valueLoad;
}

std::optional<llvm::LoadInst *>
matchVaArgStackBlock(llvm::BasicBlock &block, llvm::BasicBlock &join,
                     const FieldRef &field, uint64_t stride, llvm::PHINode *&phi,
                     llvm::Type *valueType,
                     std::set<llvm::Instruction *> &matched) {
  auto *term = llvm::dyn_cast<llvm::BranchInst>(block.getTerminator());
  if (term == nullptr || term->isConditional() ||
      term->getSuccessor(0) != &join) {
    return std::nullopt;
  }
  llvm::LoadInst *overflowLoad = nullptr;
  llvm::GetElementPtrInst *nextGep = nullptr;
  llvm::StoreInst *bumpStore = nullptr;
  llvm::LoadInst *valueLoad = nullptr;
  for (llvm::Instruction &inst : block) {
    if (inst.isTerminator()) {
      continue;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (overflowLoad == nullptr) {
        std::optional<FieldRef> ref = fieldRef(load->getPointerOperand());
        if (ref && ref->Base == field.Base && ref->Offset == 8 &&
            load->getType()->isPointerTy()) {
          overflowLoad = load;
          continue;
        }
      }
      if (valueLoad == nullptr) {
        valueLoad = load;
        continue;
      }
      return std::nullopt;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst)) {
      if (nextGep != nullptr) {
        return std::nullopt;
      }
      nextGep = gep;
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (bumpStore != nullptr) {
        return std::nullopt;
      }
      bumpStore = store;
      continue;
    }
    return std::nullopt;
  }
  if (overflowLoad == nullptr || nextGep == nullptr || bumpStore == nullptr ||
      valueLoad == nullptr) {
    return std::nullopt;
  }
  // 溢出区的步长由值大小决定（GP/FP 都一样是 8 或值大小向上取 8），
  // 和寄存器区的 stride 不一定相同（double 是 16 vs 8），所以只要求是常量。
  auto *index = llvm::dyn_cast<llvm::ConstantInt>(nextGep->getOperand(1));
  if (nextGep->getNumOperands() != 2 ||
      nextGep->getPointerOperand()->stripPointerCasts() != overflowLoad ||
      index == nullptr || index->getZExtValue() == 0) {
    return std::nullopt;
  }
  std::optional<FieldRef> storeRef = fieldRef(bumpStore->getPointerOperand());
  if (!storeRef || storeRef->Base != field.Base || storeRef->Offset != 8 ||
      stripValueCasts(bumpStore->getValueOperand()) != nextGep) {
    return std::nullopt;
  }
  if (stripValueCasts(valueLoad->getPointerOperand()) != nextGep ||
      valueLoad->getType() != valueType) {
    return std::nullopt;
  }
  for (llvm::User *user : valueLoad->users()) {
    if (user != phi) {
      return std::nullopt;
    }
  }
  matched.insert(overflowLoad);
  matched.insert(nextGep);
  matched.insert(bumpStore);
  matched.insert(valueLoad);
  return valueLoad;
}

std::optional<ManualVaArg> matchManualVaArg(llvm::BranchInst &branch) {
  if (!branch.isConditional()) {
    return std::nullopt;
  }
  auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(branch.getCondition());
  if (cmp == nullptr || cmp->getPredicate() != llvm::CmpInst::ICMP_ULT) {
    return std::nullopt;
  }
  auto *limit = llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(1));
  auto *offsetLoad = llvm::dyn_cast<llvm::LoadInst>(
      stripValueCasts(cmp->getOperand(0)));
  if (limit == nullptr || offsetLoad == nullptr ||
      !offsetLoad->getType()->isIntegerTy(32)) {
    return std::nullopt;
  }
  uint64_t stride = 0;
  uint64_t fieldOffset = 0;
  if (!vaArgLimits(limit->getZExtValue(), stride, fieldOffset)) {
    return std::nullopt;
  }
  std::optional<FieldRef> field = fieldRef(offsetLoad->getPointerOperand());
  if (!field || field->Base == nullptr || field->Offset != fieldOffset) {
    return std::nullopt;
  }
  llvm::BasicBlock *first = branch.getSuccessor(0);
  llvm::BasicBlock *second = branch.getSuccessor(1);
  if (first == second) {
    return std::nullopt;
  }
  for (unsigned order = 0; order < 2; ++order) {
    llvm::BasicBlock *reg = order == 0 ? first : second;
    llvm::BasicBlock *stack = order == 0 ? second : first;
    if (reg->getSinglePredecessor() != branch.getParent() ||
        stack->getSinglePredecessor() != branch.getParent()) {
      continue;
    }
    llvm::BasicBlock *join =
        llvm::cast<llvm::BranchInst>(reg->getTerminator())->getSuccessor(0);
    if (join == nullptr || llvm::cast<llvm::BranchInst>(stack->getTerminator())
                                ->getSuccessor(0) != join) {
      continue;
    }
    llvm::PHINode *phi = nullptr;
    for (llvm::Instruction &inst : *join) {
      auto *candidate = llvm::dyn_cast<llvm::PHINode>(&inst);
      if (candidate == nullptr) {
        break;
      }
      if (candidate->getNumIncomingValues() != 2 ||
          candidate->getIncomingBlock(0) == nullptr) {
        continue;
      }
      llvm::BasicBlock *in0 = candidate->getIncomingBlock(0);
      llvm::BasicBlock *in1 = candidate->getIncomingBlock(1);
      if ((in0 == reg && in1 == stack) || (in0 == stack && in1 == reg)) {
        phi = candidate;
        break;
      }
    }
    if (phi == nullptr) {
      continue;
    }
    std::set<llvm::Instruction *> matched;
    llvm::Type *valueType = nullptr;
    std::optional<llvm::LoadInst *> regLoad =
        matchVaArgRegBlock(*reg, *join, *field, *cmp->getOperand(0), stride, phi,
                           valueType, matched);
    if (!regLoad.has_value() || valueType == nullptr) {
      continue;
    }
    std::optional<llvm::LoadInst *> stackLoad = matchVaArgStackBlock(
        *stack, *join, *field, stride, phi, valueType, matched);
    if (!stackLoad.has_value()) {
      continue;
    }
    // 完整性：两块里所有非终结指令都必须在 matched 里；offset 的所有使用者
    // 只能是那次比较或 matched 里的指令——否则删掉它们会破坏别处。
    bool complete = true;
    for (llvm::Instruction &inst : *reg) {
      if (!inst.isTerminator() && matched.count(&inst) == 0) {
        complete = false;
        break;
      }
    }
    if (complete) {
      for (llvm::Instruction &inst : *stack) {
        if (!inst.isTerminator() && matched.count(&inst) == 0) {
          complete = false;
          break;
        }
      }
    }
    if (complete) {
      for (llvm::User *user : offsetLoad->users()) {
        auto *userInst = llvm::dyn_cast<llvm::Instruction>(user);
        if (userInst == nullptr ||
            (userInst != cmp && matched.count(userInst) == 0)) {
          complete = false;
          break;
        }
      }
    }
    if (!complete) {
      continue;
    }
    ManualVaArg result;
    result.Branch = &branch;
    result.Reg = reg;
    result.Stack = stack;
    result.Join = join;
    result.Phi = phi;
    result.VaList = field->Base;
    result.ValueType = valueType;
    result.FieldOffset = fieldOffset;
    result.Stride = stride;
    return result;
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// Stage 2b：GCC O2/Os 把 va_arg 循环寄存器提升之后，gp_offset/overflow_arg_area
// 只保留在 SSA PHI 里，循环出口才把最终值写回 va_list。下面两个折叠器只认
// 这一种固定形态，任何一项对不上都整体放弃（返回 0，不改 IR）。
// ---------------------------------------------------------------------------

bool isVaStartCall(const llvm::Instruction &instruction) {
  auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
  if (call == nullptr) {
    return false;
  }
  if (const llvm::Function *callee = call->getCalledFunction()) {
    if (callee->getName().starts_with("llvm.va_start")) {
      return true;
    }
  }
  return call->getIntrinsicID() == llvm::Intrinsic::vastart;
}

bool isFoldableVaArgLoadType(llvm::Type *type) {
  if (type->isPointerTy()) {
    return true;
  }
  auto *integer = llvm::dyn_cast<llvm::IntegerType>(type);
  return integer != nullptr &&
         (integer->getBitWidth() == 32 || integer->getBitWidth() == 64);
}

std::optional<uint64_t> frameOffsetInRange(llvm::Value *pointer,
                                           llvm::AllocaInst *frame,
                                           uint64_t rangeBegin,
                                           uint64_t rangeEnd) {
  std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
      frameSlot(pointer);
  if (!slot || slot->first != frame || slot->second < rangeBegin ||
      slot->second >= rangeEnd) {
    return std::nullopt;
  }
  return slot->second;
}

bool isFrameAddressInteger(llvm::Value *value, llvm::AllocaInst *frame,
                           uint64_t frameOffset) {
  auto *pointerToInt = llvm::dyn_cast<llvm::PtrToIntInst>(value);
  if (pointerToInt == nullptr) {
    return false;
  }
  std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
      frameSlot(pointerToInt->getPointerOperand());
  return slot.has_value() && slot->first == frame &&
         slot->second == frameOffset;
}

bool isSliceOfInteger(llvm::Value *value, llvm::Value *source, uint64_t lo,
                      uint64_t width) {
  auto *sourceType = llvm::dyn_cast<llvm::IntegerType>(source->getType());
  auto *valueType = llvm::dyn_cast<llvm::IntegerType>(value->getType());
  if (sourceType == nullptr || valueType == nullptr ||
      valueType->getBitWidth() != width) {
    return false;
  }
  const uint64_t sourceWidth = sourceType->getBitWidth();
  if (lo == 0 && width == sourceWidth) {
    return stripValueCasts(value) == stripValueCasts(source);
  }
  if (lo >= sourceWidth) {
    return false;
  }
  auto *trunc = llvm::dyn_cast<llvm::TruncInst>(value);
  if (trunc == nullptr) {
    return false;
  }
  llvm::Value *inner = trunc->getOperand(0);
  if (lo == 0) {
    return stripValueCasts(inner) == stripValueCasts(source);
  }
  auto *shift = llvm::dyn_cast<llvm::BinaryOperator>(inner);
  if (shift == nullptr || shift->getOpcode() != llvm::Instruction::LShr) {
    return false;
  }
  auto *amount = llvm::dyn_cast<llvm::ConstantInt>(shift->getOperand(1));
  return amount != nullptr && amount->getZExtValue() == lo &&
         stripValueCasts(shift->getOperand(0)) == stripValueCasts(source);
}

bool isSliceOfAddress(llvm::Value *value, llvm::Value *source, uint64_t lo,
                      uint64_t width) {
  return isSliceOfInteger(value, source, lo, width);
}

// 一个被寄存器提升的 va_list 计数器通道：可以是单个 PHI，也可以是 range SSA
// 在头块里用 zext+shl+or 拼出来的多段连续 PHI。Families[i] 是第 i 段在循环
// 出口仍代表同一计数器的 PHI 家族（头段 PHI、latch 段 PHI、出口段 PHI）。
struct LoopCounterSegment {
  llvm::PHINode *Phi = nullptr;
  uint64_t Lo = 0;
  uint64_t Width = 0;
};

struct LoopCounterChannel {
  std::vector<LoopCounterSegment> Segments;
  std::vector<std::set<llvm::Value *>> Families;
  uint64_t TotalWidth = 0;
  llvm::Value *FullReassembly = nullptr;

  bool isSingle() const { return Segments.size() == 1; }

  bool familyContains(size_t index, llvm::Value *value) const {
    return index < Families.size() &&
           Families[index].count(stripValueCasts(value)) != 0;
  }
};

bool isWidenedInteger(llvm::Value *value, llvm::Value *narrow) {
  if (stripValueCasts(value) == stripValueCasts(narrow)) {
    return true;
  }
  auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value);
  return zext != nullptr &&
         stripValueCasts(zext->getOperand(0)) == stripValueCasts(narrow);
}

bool matchSaveAreaBase(llvm::Value *value, llvm::AllocaInst *frame,
                       uint64_t saveAreaOffset, uint64_t vaListOffset,
                       llvm::CallBase &vaStartCall,
                       llvm::DominatorTree &dominatorTree,
                       llvm::LoadInst *&regSaveLoad) {
  regSaveLoad = nullptr;
  if (isFrameAddressInteger(value, frame, saveAreaOffset)) {
    return true;
  }
  auto *load = llvm::dyn_cast<llvm::LoadInst>(stripValueCasts(value));
  if (load == nullptr || !load->getType()->isIntegerTy(64) ||
      load->isVolatile() || load->isAtomic()) {
    return false;
  }
  std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
      frameSlot(load->getPointerOperand());
  if (!slot || slot->first != frame || slot->second != vaListOffset + 16) {
    return false;
  }
  if (load->getParent() == vaStartCall.getParent()) {
    if (!vaStartCall.comesBefore(load)) {
      return false;
    }
  } else if (!dominatorTree.dominates(vaStartCall.getParent(),
                                      load->getParent())) {
    return false;
  }
  regSaveLoad = load;
  return true;
}

struct RegisterSaveAddress {
  llvm::BinaryOperator *Add = nullptr;
  llvm::LoadInst *RegSaveLoad = nullptr;
};

std::optional<RegisterSaveAddress> findRegisterSaveAddress(
    llvm::BasicBlock &block, llvm::AllocaInst *frame,
    uint64_t saveAreaOffset, uint64_t vaListOffset, llvm::Value *gpValue,
    llvm::CallBase &vaStartCall, llvm::DominatorTree &dominatorTree) {
  std::optional<RegisterSaveAddress> result;
  for (llvm::Instruction &instruction : block) {
    auto *add = llvm::dyn_cast<llvm::BinaryOperator>(&instruction);
    if (add == nullptr || add->getOpcode() != llvm::Instruction::Add ||
        !add->getType()->isIntegerTy(64)) {
      continue;
    }
    for (unsigned swap = 0; swap < 2; ++swap) {
      llvm::Value *base = add->getOperand(swap);
      llvm::Value *offset = add->getOperand(1 - swap);
      if (!isWidenedInteger(offset, gpValue)) {
        continue;
      }
      llvm::LoadInst *regSaveLoad = nullptr;
      if (!matchSaveAreaBase(base, frame, saveAreaOffset, vaListOffset,
                             vaStartCall, dominatorTree, regSaveLoad)) {
        continue;
      }
      if (result.has_value()) {
        // 同一个块里两条都能当 save_area + gp_offset 的加法：无法判断哪条
        // 真的被负载使用，保守放弃。
        return std::nullopt;
      }
      result = RegisterSaveAddress{add, regSaveLoad};
    }
  }
  return result;
}

void expandPhiFamily(llvm::Function &function,
                     std::set<llvm::Value *> &family) {
  bool changed = true;
  while (changed) {
    changed = false;
    for (llvm::BasicBlock &block : function) {
      for (llvm::PHINode &phi : block.phis()) {
        if (family.count(&phi) != 0) {
          continue;
        }
        bool allIncomingInFamily = true;
        bool hasIncoming = false;
        for (llvm::Value *incoming : phi.incoming_values()) {
          llvm::Value *stripped = stripValueCasts(incoming);
          if (stripped == &phi) {
            continue;
          }
          hasIncoming = true;
          if (family.count(stripped) == 0) {
            allIncomingInFamily = false;
            break;
          }
        }
        if (allIncomingInFamily && hasIncoming) {
          family.insert(&phi);
          changed = true;
        }
      }
    }
  }
}

void collectSliceInstructions(llvm::Value *value,
                              std::set<llvm::Instruction *> &build) {
  auto *trunc = llvm::dyn_cast<llvm::TruncInst>(value);
  if (trunc == nullptr) {
    return;
  }
  build.insert(trunc);
  auto *shift = llvm::dyn_cast<llvm::BinaryOperator>(trunc->getOperand(0));
  if (shift != nullptr && shift->getOpcode() == llvm::Instruction::LShr) {
    build.insert(shift);
  }
}

struct AddressSegment {
  llvm::PHINode *Phi = nullptr;
  uint64_t Lo = 0;
  uint64_t Width = 0;
};

bool collectAddressSegments(llvm::Value *value,
                            std::vector<AddressSegment> &segments,
                            std::set<llvm::Instruction *> &build) {
  value = value->stripPointerCasts();
  if (auto *orInstruction = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    if (orInstruction->getOpcode() == llvm::Instruction::Or) {
      build.insert(orInstruction);
      return collectAddressSegments(orInstruction->getOperand(0), segments,
                                    build) &&
             collectAddressSegments(orInstruction->getOperand(1), segments,
                                    build);
    }
    if (orInstruction->getOpcode() == llvm::Instruction::Shl) {
      auto *amount =
          llvm::dyn_cast<llvm::ConstantInt>(orInstruction->getOperand(1));
      if (amount == nullptr) {
        return false;
      }
      build.insert(orInstruction);
      llvm::Value *inner = orInstruction->getOperand(0);
      if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(inner)) {
        build.insert(zext);
        inner = zext->getOperand(0);
      }
      auto *phi = llvm::dyn_cast<llvm::PHINode>(inner);
      if (phi == nullptr || !phi->getType()->isIntegerTy()) {
        return false;
      }
      segments.push_back(
          AddressSegment{phi, amount->getZExtValue(),
                         phi->getType()->getIntegerBitWidth()});
      return true;
    }
  }
  if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
    build.insert(zext);
    value = zext->getOperand(0);
  }
  auto *phi = llvm::dyn_cast<llvm::PHINode>(value);
  if (phi == nullptr || !phi->getType()->isIntegerTy()) {
    return false;
  }
  segments.push_back(
      AddressSegment{phi, 0, phi->getType()->getIntegerBitWidth()});
  return true;
}

bool collectCounterChannel(llvm::Value *value, llvm::BasicBlock &header,
                           LoopCounterChannel &channel,
                           std::set<llvm::Instruction *> &build,
                           llvm::ArrayRef<uint64_t> allowedWidths) {
  std::vector<AddressSegment> raw;
  std::set<llvm::Instruction *> localBuild;
  if (!collectAddressSegments(value, raw, localBuild) || raw.empty()) {
    return false;
  }
  std::sort(raw.begin(), raw.end(),
            [](const AddressSegment &lhs, const AddressSegment &rhs) {
              return lhs.Lo < rhs.Lo;
            });
  uint64_t expected = 0;
  std::vector<LoopCounterSegment> segments;
  for (const AddressSegment &segment : raw) {
    if (segment.Phi == nullptr || segment.Width == 0 ||
        segment.Lo != expected || segment.Lo + segment.Width > 64 ||
        segment.Phi->getParent() != &header ||
        segment.Phi->getNumIncomingValues() != 2 ||
        !segment.Phi->getType()->isIntegerTy() ||
        segment.Phi->getType()->getIntegerBitWidth() != segment.Width) {
      return false;
    }
    segments.push_back(
        LoopCounterSegment{segment.Phi, segment.Lo, segment.Width});
    expected += segment.Width;
  }
  if (expected == 0 ||
      std::find(allowedWidths.begin(), allowedWidths.end(), expected) ==
          allowedWidths.end()) {
    return false;
  }
  channel.Segments = std::move(segments);
  channel.TotalWidth = expected;
  channel.FullReassembly = value;
  build.insert(localBuild.begin(), localBuild.end());
  return true;
}


void initializeChannelFamilies(llvm::Function &function,
                               LoopCounterChannel &channel,
                               llvm::ArrayRef<llvm::PHINode *> latchPhis) {
  channel.Families.clear();
  channel.Families.resize(channel.Segments.size());
  for (size_t index = 0; index < channel.Segments.size(); ++index) {
    channel.Families[index].insert(channel.Segments[index].Phi);
    if (index < latchPhis.size() && latchPhis[index] != nullptr) {
      channel.Families[index].insert(latchPhis[index]);
      // matchGpLatch/validateOvfChannel 已严格验证 latchPhi 的两个 incoming
      // 恰好是 segment.Phi 与 next 的对应切片。出口 PHI（例如 O2/echo
      // bb_5075 的延迟写回 PHI）直接汇合 next 切片，必须把 next 切片也纳入
      // 家族，expandPhiFamily 才会把它认成出口 PHI。
      for (llvm::Value *incoming : latchPhis[index]->incoming_values()) {
        channel.Families[index].insert(stripValueCasts(incoming));
      }
    }
    expandPhiFamily(function, channel.Families[index]);
  }
}

std::optional<size_t> findChannelSegment(const LoopCounterChannel &channel,
                                         llvm::Value *phi, uint64_t lo,
                                         uint64_t width) {
  for (size_t index = 0; index < channel.Segments.size(); ++index) {
    const LoopCounterSegment &segment = channel.Segments[index];
    if (segment.Lo == lo && segment.Width == width &&
        (phi == segment.Phi || channel.familyContains(index, phi))) {
      return index;
    }
  }
  return std::nullopt;
}

bool collectChannelValueSegments(llvm::Value *value,
                                 const LoopCounterChannel &channel,
                                 std::vector<LoopCounterSegment> &segments,
                                 std::set<llvm::Instruction *> &build) {
  std::vector<AddressSegment> raw;
  std::set<llvm::Instruction *> localBuild;
  if (!collectAddressSegments(value, raw, localBuild) || raw.empty()) {
    return false;
  }
  std::sort(raw.begin(), raw.end(),
            [](const AddressSegment &lhs, const AddressSegment &rhs) {
              return lhs.Lo < rhs.Lo;
            });
  uint64_t expected = 0;
  for (const AddressSegment &segment : raw) {
    if (segment.Phi == nullptr || segment.Width == 0 ||
        segment.Lo != expected ||
        !findChannelSegment(channel, segment.Phi, segment.Lo,
                            segment.Width)) {
      return false;
    }
    segments.push_back(
        LoopCounterSegment{segment.Phi, segment.Lo, segment.Width});
    expected += segment.Width;
  }
  if (expected == 0 || expected > channel.TotalWidth) {
    return false;
  }
  build.insert(localBuild.begin(), localBuild.end());
  return true;
}

bool matchChannelValue(llvm::Value *value, const LoopCounterChannel &channel,
                       bool allowZeroExtendedPrefix,
                       std::set<llvm::Instruction *> &build) {
  std::vector<LoopCounterSegment> segments;
  std::set<llvm::Instruction *> localBuild;
  if (!collectChannelValueSegments(value, channel, segments, localBuild)) {
    return false;
  }
  const uint64_t covered = segments.back().Lo + segments.back().Width;
  if (covered != channel.TotalWidth &&
      (!allowZeroExtendedPrefix || covered < 8)) {
    return false;
  }
  build.insert(localBuild.begin(), localBuild.end());
  return true;
}

struct ChannelSlicePiece {
  llvm::PHINode *Phi = nullptr;
  uint64_t Lo = 0;
  uint64_t Width = 0;
};

bool expandChannelSlice(llvm::Value *value, uint64_t base, uint64_t clip,
                        std::vector<ChannelSlicePiece> &pieces,
                        std::set<llvm::Instruction *> &build) {
  value = value->stripPointerCasts();
  if (base >= clip) {
    return true;
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    if (!phi->getType()->isIntegerTy()) {
      return false;
    }
    const uint64_t width = phi->getType()->getIntegerBitWidth();
    if (base + width > clip) {
      return false;
    }
    pieces.push_back(ChannelSlicePiece{phi, base, width});
    return true;
  }
  if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(value)) {
    if (!trunc->getType()->isIntegerTy()) {
      return false;
    }
    const uint64_t width = trunc->getType()->getIntegerBitWidth();
    const uint64_t childClip = std::min(clip, base + width);
    build.insert(trunc);
    return expandChannelSlice(trunc->getOperand(0), base, childClip, pieces,
                              build);
  }
  if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
    if (!zext->getType()->isIntegerTy()) {
      return false;
    }
    build.insert(zext);
    return expandChannelSlice(zext->getOperand(0), base, clip, pieces, build);
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    if (binary->getOpcode() == llvm::Instruction::Or) {
      build.insert(binary);
      return expandChannelSlice(binary->getOperand(0), base, clip, pieces,
                                build) &&
             expandChannelSlice(binary->getOperand(1), base, clip, pieces,
                                build);
    }
    if (binary->getOpcode() == llvm::Instruction::Shl) {
      auto *amount = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (amount == nullptr) {
        return false;
      }
      build.insert(binary);
      return expandChannelSlice(binary->getOperand(0),
                                base + amount->getZExtValue(), clip, pieces,
                                build);
    }
  }
  return false;
}

bool isSliceOfChannel(llvm::Value *value, const LoopCounterChannel &channel,
                      llvm::Value *fullReassembly, uint64_t lo, uint64_t width,
                      std::set<llvm::Instruction *> &build) {
  std::set<llvm::Instruction *> localBuild;
  if (fullReassembly != nullptr &&
      isSliceOfInteger(value, fullReassembly, lo, width)) {
    collectSliceInstructions(value, localBuild);
    build.insert(localBuild.begin(), localBuild.end());
    return true;
  }
  std::vector<ChannelSlicePiece> pieces;
  if (!expandChannelSlice(value, lo, lo + width, pieces, localBuild)) {
    return false;
  }
  std::sort(pieces.begin(), pieces.end(),
            [](const ChannelSlicePiece &lhs, const ChannelSlicePiece &rhs) {
              return lhs.Lo < rhs.Lo;
            });
  uint64_t expected = lo;
  for (const ChannelSlicePiece &piece : pieces) {
    if (piece.Phi == nullptr || piece.Width == 0 ||
        piece.Lo != expected ||
        !findChannelSegment(channel, piece.Phi, piece.Lo, piece.Width)) {
      return false;
    }
    expected += piece.Width;
  }
  if (expected != lo + width) {
    return false;
  }
  build.insert(localBuild.begin(), localBuild.end());
  return true;
}

bool matchSplitAddress(llvm::Value *address, llvm::BasicBlock &join,
                       llvm::BasicBlock &reg, llvm::BasicBlock &stack,
                       llvm::Value *regAddress,
                       const LoopCounterChannel &ovfChannel,
                       llvm::Value *ovfReassembly,
                       std::set<llvm::Instruction *> &build) {
  std::vector<AddressSegment> segments;
  if (!collectAddressSegments(address, segments, build) ||
      segments.empty()) {
    return false;
  }
  std::sort(segments.begin(), segments.end(),
            [](const AddressSegment &lhs, const AddressSegment &rhs) {
              return lhs.Lo < rhs.Lo;
            });
  uint64_t expected = 0;
  for (const AddressSegment &segment : segments) {
    if (segment.Phi == nullptr || segment.Width == 0 ||
        segment.Lo != expected || segment.Lo + segment.Width > 64 ||
        segment.Phi->getParent() != &join ||
        segment.Phi->getNumIncomingValues() != 2) {
      return false;
    }
    llvm::Value *regIncoming = nullptr;
    llvm::Value *stackIncoming = nullptr;
    for (unsigned index = 0; index < segment.Phi->getNumIncomingValues();
         ++index) {
      llvm::BasicBlock *block = segment.Phi->getIncomingBlock(index);
      if (block == &reg) {
        regIncoming = segment.Phi->getIncomingValue(index);
      } else if (block == &stack) {
        stackIncoming = segment.Phi->getIncomingValue(index);
      } else {
        return false;
      }
    }
    if (regIncoming == nullptr || stackIncoming == nullptr ||
        !isSliceOfAddress(regIncoming, regAddress, segment.Lo,
                          segment.Width) ||
        !isSliceOfChannel(stackIncoming, ovfChannel, ovfReassembly,
                          segment.Lo, segment.Width, build)) {
      return false;
    }
    build.insert(segment.Phi);
    collectSliceInstructions(regIncoming, build);
    expected += segment.Width;
  }
  return expected == 64;
}

std::optional<llvm::Value *> integerSliceSource(llvm::Value *value,
                                                uint64_t lo, uint64_t width) {
  auto *valueType = llvm::dyn_cast<llvm::IntegerType>(value->getType());
  if (valueType == nullptr || valueType->getBitWidth() != width) {
    return std::nullopt;
  }
  if (lo == 0 && width == 64) {
    return stripValueCasts(value);
  }
  auto *trunc = llvm::dyn_cast<llvm::TruncInst>(value);
  if (trunc == nullptr) {
    return std::nullopt;
  }
  llvm::Value *inner = trunc->getOperand(0);
  if (lo == 0) {
    auto *innerType = llvm::dyn_cast<llvm::IntegerType>(inner->getType());
    if (innerType == nullptr || innerType->getBitWidth() < width) {
      return std::nullopt;
    }
    return stripValueCasts(inner);
  }
  auto *shift = llvm::dyn_cast<llvm::BinaryOperator>(inner);
  if (shift == nullptr || shift->getOpcode() != llvm::Instruction::LShr) {
    return std::nullopt;
  }
  auto *amount = llvm::dyn_cast<llvm::ConstantInt>(shift->getOperand(1));
  if (amount == nullptr || amount->getZExtValue() != lo) {
    return std::nullopt;
  }
  llvm::Value *source = stripValueCasts(shift->getOperand(0));
  if (!source->getType()->isIntegerTy(64)) {
    return std::nullopt;
  }
  return source;
}

struct ChannelAdd {
  llvm::BinaryOperator *Add = nullptr;
  llvm::Value *Value = nullptr;
  std::set<llvm::Instruction *> Build;
};

std::optional<ChannelAdd> findChannelAdd(llvm::BasicBlock &block,
                                         const LoopCounterChannel &channel,
                                         uint64_t constant) {
  std::optional<ChannelAdd> result;
  for (llvm::Instruction &instruction : block) {
    auto *add = llvm::dyn_cast<llvm::BinaryOperator>(&instruction);
    if (add == nullptr || add->getOpcode() != llvm::Instruction::Add ||
        !add->getType()->isIntegerTy(channel.TotalWidth)) {
      continue;
    }
    for (unsigned swap = 0; swap < 2; ++swap) {
      auto *amount =
          llvm::dyn_cast<llvm::ConstantInt>(add->getOperand(1 - swap));
      if (amount == nullptr || amount->getZExtValue() != constant) {
        continue;
      }
      std::set<llvm::Instruction *> build;
      if (!matchChannelValue(add->getOperand(swap), channel,
                             /*allowZeroExtendedPrefix=*/false, build)) {
        continue;
      }
      if (result.has_value()) {
        return std::nullopt;
      }
      result = ChannelAdd{add, add->getOperand(swap), std::move(build)};
    }
  }
  return result;
}

uint64_t widthMask(uint64_t width) {
  return width >= 64 ? ~uint64_t{0} : ((uint64_t{1} << width) - 1);
}

bool matchGpChannel(llvm::BasicBlock &header, llvm::Value *compared,
                    uint64_t initialGp, llvm::BasicBlock *&preheader,
                    llvm::BasicBlock *&latch, LoopCounterChannel &channel,
                    std::set<llvm::Instruction *> &build) {
  static const uint64_t widths[] = {8, 16, 32, 64};
  if (!collectCounterChannel(compared, header, channel, build, widths)) {
    return false;
  }
  std::set<llvm::BasicBlock *> candidates;
  for (const LoopCounterSegment &segment : channel.Segments) {
    const uint64_t expected =
        (initialGp >> segment.Lo) & widthMask(segment.Width);
    for (unsigned index = 0; index < segment.Phi->getNumIncomingValues();
         ++index) {
      auto *constant = llvm::dyn_cast<llvm::ConstantInt>(
          segment.Phi->getIncomingValue(index));
      if (constant == nullptr ||
          (constant->getZExtValue() & widthMask(segment.Width)) !=
              expected) {
        continue;
      }
      candidates.insert(segment.Phi->getIncomingBlock(index));
    }
  }
  candidates.erase(&header);
  if (candidates.size() != 1) {
    return false;
  }
  preheader = *candidates.begin();
  std::optional<llvm::BasicBlock *> commonLatch;
  for (const LoopCounterSegment &segment : channel.Segments) {
    const uint64_t expected =
        (initialGp >> segment.Lo) & widthMask(segment.Width);
    bool sawPreheader = false;
    llvm::BasicBlock *other = nullptr;
    for (unsigned index = 0; index < segment.Phi->getNumIncomingValues();
         ++index) {
      llvm::BasicBlock *block = segment.Phi->getIncomingBlock(index);
      if (block == preheader) {
        auto *constant = llvm::dyn_cast<llvm::ConstantInt>(
            segment.Phi->getIncomingValue(index));
        if (constant == nullptr ||
            (constant->getZExtValue() & widthMask(segment.Width)) !=
                expected) {
          return false;
        }
        sawPreheader = true;
      } else {
        if (other != nullptr && other != block) {
          return false;
        }
        other = block;
      }
    }
    if (!sawPreheader || other == nullptr) {
      return false;
    }
    if (!commonLatch.has_value()) {
      commonLatch = other;
    } else if (*commonLatch != other) {
      return false;
    }
  }
  if (!commonLatch.has_value()) {
    return false;
  }
  latch = *commonLatch;
  return latch != &header && latch != preheader;
}

bool matchGpLatch(llvm::BasicBlock &reg, llvm::BasicBlock &stack,
                  llvm::BasicBlock &latch,
                  const LoopCounterChannel &channel, llvm::Value *gpNext,
                  std::vector<llvm::PHINode *> &latchPhis) {
  for (const LoopCounterSegment &segment : channel.Segments) {
    auto *latchPhi = llvm::dyn_cast<llvm::PHINode>(
        stripValueCasts(segment.Phi->getIncomingValueForBlock(&latch)));
    if (latchPhi == nullptr || latchPhi->getNumIncomingValues() != 2) {
      return false;
    }
    bool regOk = false;
    bool stackOk = false;
    for (unsigned index = 0; index < latchPhi->getNumIncomingValues();
         ++index) {
      llvm::BasicBlock *block = latchPhi->getIncomingBlock(index);
      llvm::Value *incoming = latchPhi->getIncomingValue(index);
      if (block == &reg) {
        if (!isSliceOfInteger(incoming, gpNext, segment.Lo,
                              segment.Width)) {
          return false;
        }
        regOk = true;
      } else if (block == &stack) {
        if (stripValueCasts(incoming) != segment.Phi) {
          return false;
        }
        stackOk = true;
      } else {
        return false;
      }
    }
    if (!regOk || !stackOk) {
      return false;
    }
    latchPhis.push_back(latchPhi);
  }
  return true;
}

struct OvfChannelMatch {
  LoopCounterChannel Channel;
  llvm::Value *Value = nullptr;
  llvm::BinaryOperator *Next = nullptr;
  std::set<llvm::Instruction *> Build;
};

std::optional<OvfChannelMatch> validateOvfChannel(
    llvm::Function &function, llvm::BasicBlock &reg,
    llvm::BasicBlock &stack, llvm::BasicBlock &preheader,
    llvm::BasicBlock &latch,
    const NativeStackAddressAnalysis &stackAddresses, uint64_t fixedGp,
    LoopCounterChannel channel, llvm::Value *value,
    llvm::BinaryOperator *next, std::set<llvm::Instruction *> build) {
  llvm::Value *initValue = nullptr;
  for (const LoopCounterSegment &segment : channel.Segments) {
    llvm::Value *preheaderIncoming = nullptr;
    llvm::Value *latchIncoming = nullptr;
    for (unsigned index = 0; index < segment.Phi->getNumIncomingValues();
         ++index) {
      llvm::BasicBlock *block = segment.Phi->getIncomingBlock(index);
      if (block == &preheader) {
        preheaderIncoming = segment.Phi->getIncomingValue(index);
      } else if (block == &latch) {
        latchIncoming = segment.Phi->getIncomingValue(index);
      } else {
        return std::nullopt;
      }
    }
    if (preheaderIncoming == nullptr || latchIncoming == nullptr) {
      return std::nullopt;
    }
    std::optional<llvm::Value *> source =
        integerSliceSource(preheaderIncoming, segment.Lo, segment.Width);
    if (!source || !(*source)->getType()->isIntegerTy(64) ||
        !isSliceOfInteger(preheaderIncoming, *source, segment.Lo,
                          segment.Width)) {
      return std::nullopt;
    }
    if (initValue == nullptr) {
      initValue = *source;
    } else if (stripValueCasts(initValue) != stripValueCasts(*source)) {
      return std::nullopt;
    }
    collectSliceInstructions(preheaderIncoming, build);
  }
  std::optional<NativeStackAddress> initialAddress =
      stackAddresses.addressForIntegerValue(initValue);
  if (!initialAddress ||
      initialAddress->Kind != NativeStackAddressKind::EntryStackPointer ||
      initialAddress->Offset < 8 || initialAddress->Offset % 8 != 0) {
    return std::nullopt;
  }
  if (fixedGp < 6 && initialAddress->Offset != 8) {
    return std::nullopt;
  }
  if (next == nullptr || next->getParent() != &stack ||
      next->getType() != value->getType()) {
    return std::nullopt;
  }
  bool nextOk = false;
  for (unsigned swap = 0; swap < 2; ++swap) {
    auto *amount =
        llvm::dyn_cast<llvm::ConstantInt>(next->getOperand(1 - swap));
    if (amount != nullptr && amount->getZExtValue() == 8 &&
        next->getOperand(swap) == value) {
      nextOk = true;
    }
  }
  if (!nextOk) {
    return std::nullopt;
  }

  std::vector<llvm::PHINode *> latchPhis;
  for (const LoopCounterSegment &segment : channel.Segments) {
    auto *latchPhi = llvm::dyn_cast<llvm::PHINode>(
        stripValueCasts(segment.Phi->getIncomingValueForBlock(&latch)));
    if (latchPhi == nullptr || latchPhi->getNumIncomingValues() != 2) {
      return std::nullopt;
    }
    bool regOk = false;
    bool stackOk = false;
    for (unsigned index = 0; index < latchPhi->getNumIncomingValues();
         ++index) {
      llvm::BasicBlock *block = latchPhi->getIncomingBlock(index);
      llvm::Value *incoming = latchPhi->getIncomingValue(index);
      if (block == &reg) {
        if (stripValueCasts(incoming) != segment.Phi) {
          return std::nullopt;
        }
        regOk = true;
      } else if (block == &stack) {
        if (!isSliceOfInteger(incoming, next, segment.Lo,
                              segment.Width)) {
          return std::nullopt;
        }
        collectSliceInstructions(incoming, build);
        stackOk = true;
      } else {
        return std::nullopt;
      }
    }
    if (!regOk || !stackOk) {
      return std::nullopt;
    }
    latchPhis.push_back(latchPhi);
  }

  initializeChannelFamilies(function, channel, latchPhis);
  return OvfChannelMatch{std::move(channel), value, next, std::move(build)};
}

std::vector<OvfChannelMatch> collectOvfChannelMatches(
    llvm::Function &function, llvm::BasicBlock &header,
    llvm::BasicBlock &reg, llvm::BasicBlock &stack,
    llvm::BasicBlock &preheader, llvm::BasicBlock &latch,
    const NativeStackAddressAnalysis &stackAddresses, uint64_t fixedGp) {
  std::vector<OvfChannelMatch> matches;
  for (llvm::PHINode &phi : header.phis()) {
    if (!phi.getType()->isIntegerTy(64) ||
        phi.getNumIncomingValues() != 2) {
      continue;
    }
    LoopCounterChannel channel;
    channel.Segments.push_back(LoopCounterSegment{&phi, 0, 64});
    channel.TotalWidth = 64;
    channel.FullReassembly = &phi;
    std::optional<ChannelAdd> next = findChannelAdd(stack, channel, 8);
    if (!next.has_value()) {
      continue;
    }
    std::optional<OvfChannelMatch> match = validateOvfChannel(
        function, reg, stack, preheader, latch, stackAddresses, fixedGp,
        channel, next->Value, next->Add, std::move(next->Build));
    if (match.has_value()) {
      matches.push_back(std::move(*match));
    }
  }

  static const uint64_t ovfWidths[] = {64};
  for (llvm::Instruction &instruction : stack) {
    auto *add = llvm::dyn_cast<llvm::BinaryOperator>(&instruction);
    if (add == nullptr || add->getOpcode() != llvm::Instruction::Add ||
        !add->getType()->isIntegerTy(64)) {
      continue;
    }
    for (unsigned swap = 0; swap < 2; ++swap) {
      auto *amount =
          llvm::dyn_cast<llvm::ConstantInt>(add->getOperand(1 - swap));
      if (amount == nullptr || amount->getZExtValue() != 8) {
        continue;
      }
      llvm::Value *value = add->getOperand(swap);
      std::set<llvm::Instruction *> build;
      LoopCounterChannel channel;
      if (!collectCounterChannel(value, header, channel, build,
                                 ovfWidths) ||
          channel.Segments.size() == 1) {
        continue;
      }
      bool duplicate = false;
      for (const OvfChannelMatch &existing : matches) {
        if (existing.Next == add && existing.Value == value) {
          duplicate = true;
          break;
        }
      }
      if (duplicate) {
        continue;
      }
      std::optional<OvfChannelMatch> match = validateOvfChannel(
          function, reg, stack, preheader, latch, stackAddresses, fixedGp,
          std::move(channel), value, add, std::move(build));
      if (match.has_value()) {
        matches.push_back(std::move(*match));
      }
    }
  }
  return matches;
}

struct PromotedLoopLoads {
  std::vector<llvm::LoadInst *> Loads;
  std::set<llvm::Instruction *> Build;
};

std::optional<PromotedLoopLoads> matchSharedJoinLoads(
    llvm::BasicBlock &join, llvm::BasicBlock &reg, llvm::BasicBlock &stack,
    llvm::Value *regAddress, const LoopCounterChannel &ovfChannel,
    llvm::Value *ovfReassembly) {
  llvm::LoadInst *joinLoad = nullptr;
  llvm::IntToPtrInst *joinIntToPtr = nullptr;
  std::set<llvm::Instruction *> joinBuild;
  for (llvm::Instruction &instruction : join) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr || !isFoldableVaArgLoadType(load->getType())) {
      continue;
    }
    auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(
        load->getPointerOperand()->stripPointerCasts());
    if (intToPtr == nullptr ||
        !intToPtr->getOperand(0)->getType()->isIntegerTy(64)) {
      continue;
    }
    std::set<llvm::Instruction *> build;
    if (!matchSplitAddress(intToPtr->getOperand(0), join, reg, stack,
                           regAddress, ovfChannel, ovfReassembly, build)) {
      continue;
    }
    if (joinLoad != nullptr) {
      return std::nullopt;
    }
    joinLoad = load;
    joinBuild = std::move(build);
    joinIntToPtr = intToPtr;
  }
  if (joinLoad == nullptr || joinIntToPtr == nullptr ||
      !joinIntToPtr->hasOneUse() ||
      joinIntToPtr->user_back() != joinLoad) {
    return std::nullopt;
  }
  joinBuild.insert(joinIntToPtr);
  return PromotedLoopLoads{{joinLoad}, std::move(joinBuild)};
}

std::optional<PromotedLoopLoads> matchTailDuplicatedLoads(
    llvm::BasicBlock &reg, llvm::BasicBlock &stack, llvm::Value *regAddress,
    const LoopCounterChannel &ovfChannel, llvm::Value *ovfReassembly) {
  llvm::LoadInst *regLoad = nullptr;
  llvm::IntToPtrInst *regIntToPtr = nullptr;
  for (llvm::Instruction &instruction : reg) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr || !isFoldableVaArgLoadType(load->getType())) {
      continue;
    }
    auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(
        load->getPointerOperand()->stripPointerCasts());
    if (intToPtr == nullptr ||
        !intToPtr->getOperand(0)->getType()->isIntegerTy(64) ||
        stripValueCasts(intToPtr->getOperand(0)) != regAddress) {
      continue;
    }
    if (regLoad != nullptr) {
      return std::nullopt;
    }
    regLoad = load;
    regIntToPtr = intToPtr;
  }
  if (regLoad == nullptr || regIntToPtr == nullptr ||
      !regIntToPtr->hasOneUse() ||
      regIntToPtr->user_back() != regLoad) {
    return std::nullopt;
  }

  llvm::LoadInst *stackLoad = nullptr;
  llvm::IntToPtrInst *stackIntToPtr = nullptr;
  std::set<llvm::Instruction *> stackBuild;
  for (llvm::Instruction &instruction : stack) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr || load->getType() != regLoad->getType()) {
      continue;
    }
    auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(
        load->getPointerOperand()->stripPointerCasts());
    if (intToPtr == nullptr ||
        !intToPtr->getOperand(0)->getType()->isIntegerTy(64)) {
      continue;
    }
    std::set<llvm::Instruction *> build;
    if (!isSliceOfChannel(intToPtr->getOperand(0), ovfChannel, ovfReassembly,
                          0, 64, build)) {
      continue;
    }
    if (stackLoad != nullptr) {
      return std::nullopt;
    }
    stackLoad = load;
    stackIntToPtr = intToPtr;
    stackBuild = std::move(build);
  }
  if (stackLoad == nullptr || stackIntToPtr == nullptr ||
      !stackIntToPtr->hasOneUse() ||
      stackIntToPtr->user_back() != stackLoad) {
    return std::nullopt;
  }
  stackBuild.insert(regIntToPtr);
  stackBuild.insert(stackIntToPtr);
  return PromotedLoopLoads{{regLoad, stackLoad}, std::move(stackBuild)};
}

bool valueMatchesGpChannel(llvm::Value *value,
                           const LoopCounterChannel &channel,
                           std::set<llvm::Instruction *> &build) {
  if (channel.isSingle() && channel.familyContains(0, value)) {
    return true;
  }
  return matchChannelValue(value, channel, /*allowZeroExtendedPrefix=*/true,
                           build);
}

bool valueMatchesOvfChannel(llvm::Value *value,
                            const LoopCounterChannel &channel,
                            std::set<llvm::Instruction *> &build) {
  if (channel.isSingle() && channel.familyContains(0, value)) {
    return true;
  }
  if (!value->getType()->isIntegerTy(64)) {
    return false;
  }
  return matchChannelValue(value, channel, /*allowZeroExtendedPrefix=*/false,
                           build);
}

struct PromotedLoopWritebacks {
  std::vector<llvm::StoreInst *> Stores;
  std::set<llvm::StoreInst *> OverflowStores;
  std::set<llvm::Instruction *> GpBuild;
  std::set<llvm::Instruction *> OvfBuild;
};

std::optional<PromotedLoopWritebacks> collectPromotedLoopWritebacks(
    llvm::Function &function, llvm::AllocaInst *frame, uint64_t vaListOffset,
    const LoopCounterChannel &gpChannel,
    const LoopCounterChannel &ovfChannel, llvm::LoadInst *regSaveLoad) {
  PromotedLoopWritebacks result;
  const uint64_t rangeEnd = vaListOffset + VaListSize;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      std::optional<uint64_t> offset =
          frameOffsetInRange(store->getPointerOperand(), frame,
                             vaListOffset, rangeEnd);
      if (!offset.has_value()) {
        continue;
      }
      if (*offset == vaListOffset) {
        std::set<llvm::Instruction *> build;
        if (!valueMatchesGpChannel(store->getValueOperand(), gpChannel,
                                   build)) {
          return std::nullopt;
        }
        result.GpBuild.insert(build.begin(), build.end());
        result.Stores.push_back(store);
      } else if (*offset == vaListOffset + 8) {
        std::set<llvm::Instruction *> build;
        if (!valueMatchesOvfChannel(store->getValueOperand(), ovfChannel,
                                    build)) {
          return std::nullopt;
        }
        result.OvfBuild.insert(build.begin(), build.end());
        result.Stores.push_back(store);
        result.OverflowStores.insert(store);
      } else {
        return std::nullopt;
      }
      continue;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      if (!frameOffsetInRange(load->getPointerOperand(), frame, vaListOffset,
                              rangeEnd)
               .has_value()) {
        continue;
      }
      if (regSaveLoad != nullptr && load == regSaveLoad) {
        continue;
      }
      return std::nullopt;
    }
    if (auto *vaArg = llvm::dyn_cast<llvm::VAArgInst>(&instruction)) {
      if (frameOffsetInRange(vaArg->getPointerOperand(), frame, vaListOffset,
                             rangeEnd)
              .has_value()) {
        return std::nullopt;
      }
    }
  }
  return result;
}

void eraseDeadInstructions(llvm::ArrayRef<llvm::Value *> values) {
  std::set<llvm::Instruction *> dead;
  for (llvm::Value *value : values) {
    if (auto *instruction = llvm::dyn_cast<llvm::Instruction>(value)) {
      dead.insert(instruction);
    }
  }
  // 只删除彼此闭合的死子图：只要还有子图外的使用者就保留。调用方已在
  // 匹配阶段验证过 family 没有逃逸使用，这里再做一次防御性收窄。
  bool changed = true;
  while (changed) {
    changed = false;
    for (auto it = dead.begin(); it != dead.end();) {
      bool usedOutside = false;
      for (llvm::User *user : (*it)->users()) {
        auto *userInstruction = llvm::dyn_cast<llvm::Instruction>(user);
        if (userInstruction == nullptr ||
            dead.count(userInstruction) == 0) {
          usedOutside = true;
          break;
        }
      }
      if (usedOutside) {
        it = dead.erase(it);
        changed = true;
      } else {
        ++it;
      }
    }
  }
  if (dead.empty()) {
    return;
  }

  llvm::SmallVector<llvm::Instruction *, 32> operands;
  for (llvm::Instruction *instruction : dead) {
    for (llvm::Use &operand : instruction->operands()) {
      auto *operandInstruction =
          llvm::dyn_cast<llvm::Instruction>(operand.get());
      if (operandInstruction != nullptr &&
          dead.count(operandInstruction) == 0) {
        operands.push_back(operandInstruction);
      }
    }
  }
  for (llvm::Instruction *instruction : dead) {
    instruction->dropAllReferences();
  }
  for (llvm::Instruction *instruction : dead) {
    instruction->eraseFromParent();
  }
  for (llvm::Instruction *instruction : operands) {
    if (instruction->getParent() != nullptr && instruction->use_empty() &&
        llvm::isInstructionTriviallyDead(instruction)) {
      llvm::RecursivelyDeleteTriviallyDeadInstructions(instruction);
    }
  }
}

uint64_t foldRegisterPromotedVaArgLoops(llvm::Function &function) {
  std::optional<NativeVarArgInfo> info = nativeVarArgInfo(function);
  if (!info.has_value() || info->FixedGp > 6) {
    return 0;
  }
  llvm::Module *module = function.getParent();
  if (module == nullptr) {
    return 0;
  }

  llvm::CallBase *vaStartCall = nullptr;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (!isVaStartCall(instruction)) {
      continue;
    }
    if (vaStartCall != nullptr) {
      return 0;
    }
    vaStartCall = llvm::cast<llvm::CallBase>(&instruction);
  }
  if (vaStartCall == nullptr || vaStartCall->arg_empty()) {
    return 0;
  }
  llvm::Value *apPtr = vaStartCall->getArgOperand(0);
  std::optional<std::pair<llvm::AllocaInst *, uint64_t>> apSlot =
      frameSlot(apPtr);
  if (!apSlot || apSlot->second != info->VaListOffset) {
    return 0;
  }
  llvm::AllocaInst *frame = apSlot->first;

  llvm::GlobalVariable *rsp = findNativeStackPointerGlobal(*module, "RSP");
  if (rsp == nullptr) {
    return 0;
  }
  NativeStackAddressAnalysis stackAddresses(function, rsp, "RSP");
  llvm::DominatorTree dominatorTree(function);

  const uint64_t initialGp = 8 * info->FixedGp;

  for (llvm::BasicBlock &header : function) {
    auto *branch =
        llvm::dyn_cast<llvm::BranchInst>(header.getTerminator());
    if (branch == nullptr || !branch->isConditional()) {
      continue;
    }
    auto *compare =
        llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
    if (compare == nullptr) {
      continue;
    }
    llvm::Value *compared = nullptr;
    bool isUlt = false;
    if (compare->getPredicate() == llvm::CmpInst::ICMP_ULT) {
      auto *limit =
          llvm::dyn_cast<llvm::ConstantInt>(compare->getOperand(1));
      if (limit != nullptr && limit->getZExtValue() == GpSaveAreaSize) {
        compared = compare->getOperand(0);
        isUlt = true;
      }
    } else if (compare->getPredicate() == llvm::CmpInst::ICMP_UGT) {
      auto *limit =
          llvm::dyn_cast<llvm::ConstantInt>(compare->getOperand(1));
      if (limit != nullptr &&
          limit->getZExtValue() == GpSaveAreaSize - 1) {
        compared = compare->getOperand(0);
        isUlt = false;
      }
    }
    if (compared == nullptr) {
      continue;
    }
    llvm::BasicBlock *reg = nullptr;
    llvm::BasicBlock *stack = nullptr;
    if (isUlt) {
      reg = branch->getSuccessor(0);
      stack = branch->getSuccessor(1);
    } else {
      stack = branch->getSuccessor(0);
      reg = branch->getSuccessor(1);
    }
    if (reg == nullptr || stack == nullptr || reg == stack ||
        reg->getSinglePredecessor() != &header ||
        stack->getSinglePredecessor() != &header) {
      continue;
    }
    if (!dominatorTree.dominates(vaStartCall->getParent(), &header)) {
      continue;
    }

    LoopCounterChannel gpChannel;
    std::set<llvm::Instruction *> gpHeaderBuild;
    llvm::BasicBlock *preheader = nullptr;
    llvm::BasicBlock *latch = nullptr;
    if (!matchGpChannel(header, compared, initialGp, preheader, latch,
                        gpChannel, gpHeaderBuild)) {
      continue;
    }
    if (preheader == nullptr || latch == nullptr || latch == &header ||
        latch == reg || latch == stack ||
        !dominatorTree.dominates(preheader, &header)) {
      continue;
    }

    std::optional<ChannelAdd> gpAdd =
        findChannelAdd(*reg, gpChannel, 8);
    if (!gpAdd.has_value()) {
      continue;
    }
    std::vector<llvm::PHINode *> gpLatchPhis;
    if (!matchGpLatch(*reg, *stack, *latch, gpChannel, gpAdd->Add,
                      gpLatchPhis)) {
      continue;
    }
    initializeChannelFamilies(function, gpChannel, gpLatchPhis);

    std::optional<RegisterSaveAddress> regSave = findRegisterSaveAddress(
        *reg, frame, info->SaveAreaOffset, info->VaListOffset,
        gpAdd->Value, *vaStartCall, dominatorTree);
    if (!regSave.has_value()) {
      continue;
    }

    std::vector<OvfChannelMatch> ovfMatches = collectOvfChannelMatches(
        function, header, *reg, *stack, *preheader, *latch, stackAddresses,
        info->FixedGp);
    if (ovfMatches.empty()) {
      continue;
    }

    for (OvfChannelMatch &ovfMatch : ovfMatches) {
      std::optional<PromotedLoopLoads> loads;
      auto *regTerminator =
          llvm::dyn_cast<llvm::BranchInst>(reg->getTerminator());
      auto *stackTerminator =
          llvm::dyn_cast<llvm::BranchInst>(stack->getTerminator());
      if (regTerminator != nullptr && !regTerminator->isConditional() &&
          stackTerminator != nullptr &&
          !stackTerminator->isConditional() &&
          regTerminator->getSuccessor(0) ==
              stackTerminator->getSuccessor(0)) {
        llvm::BasicBlock *join = regTerminator->getSuccessor(0);
        loads = matchSharedJoinLoads(*join, *reg, *stack, regSave->Add,
                                     ovfMatch.Channel, ovfMatch.Value);
      }
      if (!loads.has_value()) {
        loads = matchTailDuplicatedLoads(*reg, *stack, regSave->Add,
                                         ovfMatch.Channel, ovfMatch.Value);
      }
      if (!loads.has_value() || loads->Loads.empty()) {
        continue;
      }

      std::optional<PromotedLoopWritebacks> writebacks =
          collectPromotedLoopWritebacks(
              function, frame, info->VaListOffset, gpChannel,
              ovfMatch.Channel, regSave->RegSaveLoad);
      if (!writebacks.has_value()) {
        continue;
      }

      std::set<llvm::Value *> ovfFamily;
      for (const std::set<llvm::Value *> &family :
           ovfMatch.Channel.Families) {
        ovfFamily.insert(family.begin(), family.end());
      }
      for (llvm::Instruction *instruction : ovfMatch.Build) {
        ovfFamily.insert(instruction);
      }
      ovfFamily.insert(ovfMatch.Value);
      ovfFamily.insert(ovfMatch.Next);

      bool escaped = false;
      for (llvm::User *user : regSave->Add->users()) {
        auto *instruction = llvm::dyn_cast<llvm::Instruction>(user);
        if (instruction == nullptr ||
            loads->Build.count(instruction) == 0) {
          escaped = true;
          break;
        }
      }
      if (escaped) {
        continue;
      }
      if (regSave->RegSaveLoad != nullptr) {
        for (llvm::User *user : regSave->RegSaveLoad->users()) {
          if (user != regSave->Add) {
            escaped = true;
            break;
          }
        }
      }
      if (escaped) {
        continue;
      }
      for (llvm::Value *value : ovfFamily) {
        for (llvm::User *user : value->users()) {
          auto *instruction = llvm::dyn_cast<llvm::Instruction>(user);
          if (instruction == nullptr) {
            escaped = true;
            break;
          }
          if (auto *phi = llvm::dyn_cast<llvm::PHINode>(instruction);
              phi != nullptr && ovfFamily.count(phi) != 0) {
            continue;
          }
          if (ovfMatch.Build.count(instruction) != 0 ||
              writebacks->OvfBuild.count(instruction) != 0 ||
              instruction == ovfMatch.Next ||
              loads->Build.count(instruction) != 0) {
            continue;
          }
          if (auto *store =
                  llvm::dyn_cast<llvm::StoreInst>(instruction);
              store != nullptr &&
              writebacks->OverflowStores.count(store) != 0) {
            continue;
          }
          escaped = true;
          break;
        }
        if (escaped) {
          break;
        }
      }
      if (escaped) {
        continue;
      }

      for (llvm::LoadInst *load : loads->Loads) {
        llvm::IRBuilder<> builder(load);
        llvm::Value *vaList = apPtr;
        if (!vaList->getType()->isPointerTy()) {
          vaList = builder.CreateIntToPtr(
              vaList, llvm::PointerType::get(function.getContext(), 0),
              "notdec.va_arg.ap");
        }
        llvm::Value *value =
            builder.CreateVAArg(vaList, load->getType(), "notdec.va_arg");
        load->replaceAllUsesWith(value);
        load->eraseFromParent();
      }
      for (llvm::StoreInst *store : writebacks->Stores) {
        if (store->getParent() != nullptr) {
          store->eraseFromParent();
        }
      }

      std::vector<llvm::Value *> cleanup;
      cleanup.insert(cleanup.end(), loads->Build.begin(),
                     loads->Build.end());
      cleanup.insert(cleanup.end(), ovfMatch.Build.begin(),
                     ovfMatch.Build.end());
      cleanup.insert(cleanup.end(), ovfFamily.begin(), ovfFamily.end());
      cleanup.insert(cleanup.end(), writebacks->GpBuild.begin(),
                     writebacks->GpBuild.end());
      cleanup.insert(cleanup.end(), writebacks->OvfBuild.begin(),
                     writebacks->OvfBuild.end());
      cleanup.push_back(regSave->Add);
      if (regSave->RegSaveLoad != nullptr) {
        cleanup.push_back(regSave->RegSaveLoad);
      }
      eraseDeadInstructions(cleanup);
      return loads->Loads.size();
    }
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Stage 2c：GCC O3 完全展开的溢出 va_arg 线性链。每个块只做一条
// EntrySP + off 的 load，并把 EntrySP + off + 8 写回 overflow_arg_area。
// ---------------------------------------------------------------------------

struct UnrolledOverflowStep {
  llvm::BasicBlock *Block = nullptr;
  llvm::LoadInst *Load = nullptr;
  llvm::StoreInst *Store = nullptr;
};

std::optional<int64_t>
entryStackOffsetOfPointer(llvm::Value *pointer,
                          const NativeStackAddressAnalysis &stackAddresses) {
  std::optional<NativeStackAddress> address =
      stackAddresses.addressForPointer(pointer);
  if (!address.has_value() ||
      address->Kind != NativeStackAddressKind::EntryStackPointer) {
    return std::nullopt;
  }
  return address->Offset;
}

std::optional<int64_t>
entryStackOffsetOfInteger(llvm::Value *value,
                          const NativeStackAddressAnalysis &stackAddresses) {
  std::optional<NativeStackAddress> address =
      stackAddresses.addressForIntegerValue(value);
  if (!address.has_value() ||
      address->Kind != NativeStackAddressKind::EntryStackPointer) {
    return std::nullopt;
  }
  return address->Offset;
}

bool findLoadAtEntryStackOffset(
    llvm::BasicBlock &block, int64_t offset,
    const NativeStackAddressAnalysis &stackAddresses,
    llvm::LoadInst *&result) {
  result = nullptr;
  for (llvm::Instruction &instruction : block) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr || !isFoldableVaArgLoadType(load->getType())) {
      continue;
    }
    std::optional<int64_t> address =
        entryStackOffsetOfPointer(load->getPointerOperand(),
                                  stackAddresses);
    if (!address.has_value() || *address != offset) {
      continue;
    }
    if (result != nullptr) {
      result = nullptr;
      return false;
    }
    result = load;
  }
  return result != nullptr;
}

bool findOverflowStoreAtEntryStackOffset(
    llvm::BasicBlock &block, llvm::AllocaInst *frame,
    uint64_t overflowFieldOffset, int64_t offset,
    const NativeStackAddressAnalysis &stackAddresses,
    llvm::StoreInst *&result) {
  result = nullptr;
  for (llvm::Instruction &instruction : block) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    if (store == nullptr) {
      continue;
    }
    std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
        frameSlot(store->getPointerOperand());
    if (!slot || slot->first != frame ||
        slot->second != overflowFieldOffset) {
      continue;
    }
    std::optional<int64_t> address =
        entryStackOffsetOfInteger(store->getValueOperand(),
                                  stackAddresses);
    if (!address.has_value() || *address != offset) {
      continue;
    }
    if (result != nullptr) {
      result = nullptr;
      return false;
    }
    result = store;
  }
  return result != nullptr;
}

bool matchUnrolledOverflowStep(
    llvm::BasicBlock &block, llvm::AllocaInst *frame,
    uint64_t overflowFieldOffset, int64_t loadOffset,
    int64_t storeOffset, const NativeStackAddressAnalysis &stackAddresses,
    UnrolledOverflowStep &step) {
  llvm::LoadInst *load = nullptr;
  if (!findLoadAtEntryStackOffset(block, loadOffset, stackAddresses,
                                  load)) {
    return false;
  }
  llvm::StoreInst *store = nullptr;
  if (!findOverflowStoreAtEntryStackOffset(
          block, frame, overflowFieldOffset, storeOffset,
          stackAddresses, store)) {
    return false;
  }
  step = UnrolledOverflowStep{&block, load, store};
  return true;
}

bool blockHasLowerEntryStackLoad(
    llvm::BasicBlock &block, int64_t baseOffset,
    const NativeStackAddressAnalysis &stackAddresses) {
  for (llvm::Instruction &instruction : block) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr) {
      continue;
    }
    std::optional<int64_t> offset =
        entryStackOffsetOfPointer(load->getPointerOperand(),
                                  stackAddresses);
    if (offset.has_value() && *offset >= 8 && *offset < baseOffset) {
      return true;
    }
  }
  return false;
}

uint64_t foldUnrolledOverflowVaArgChains(llvm::Function &function) {
  std::optional<NativeVarArgInfo> info = nativeVarArgInfo(function);
  if (!info.has_value() || info->FixedGp > 6) {
    return 0;
  }
  llvm::Module *module = function.getParent();
  if (module == nullptr) {
    return 0;
  }

  llvm::CallBase *vaStartCall = nullptr;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (!isVaStartCall(instruction)) {
      continue;
    }
    if (vaStartCall != nullptr) {
      return 0;
    }
    vaStartCall = llvm::cast<llvm::CallBase>(&instruction);
  }
  if (vaStartCall == nullptr || vaStartCall->arg_empty()) {
    return 0;
  }
  llvm::Value *apPtr = vaStartCall->getArgOperand(0);
  std::optional<std::pair<llvm::AllocaInst *, uint64_t>> apSlot =
      frameSlot(apPtr);
  if (!apSlot || apSlot->second != info->VaListOffset) {
    return 0;
  }
  llvm::AllocaInst *frame = apSlot->first;

  llvm::GlobalVariable *rsp = findNativeStackPointerGlobal(*module, "RSP");
  if (rsp == nullptr) {
    return 0;
  }
  NativeStackAddressAnalysis stackAddresses(function, rsp, "RSP");

  const uint64_t neededGpVaArgs =
      info->FixedGp >= 6 ? 0 : 6 - info->FixedGp;
  std::vector<llvm::VAArgInst *> existingVaArgs;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *vaArg = llvm::dyn_cast<llvm::VAArgInst>(&instruction);
    if (vaArg == nullptr) {
      continue;
    }
    std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
        frameSlot(vaArg->getPointerOperand());
    if (slot && slot->first == frame &&
        slot->second == info->VaListOffset) {
      existingVaArgs.push_back(vaArg);
    }
  }
  if (existingVaArgs.size() != neededGpVaArgs) {
    return 0;
  }

  llvm::BasicBlock *previousBoundary = vaStartCall->getParent();
  if (neededGpVaArgs > 0) {
    std::vector<llvm::VAArgInst *> ordered;
    std::set<llvm::VAArgInst *> used;
    llvm::BasicBlock *current = vaStartCall->getParent();
    for (uint64_t index = 0; index < neededGpVaArgs; ++index) {
      llvm::VAArgInst *found = nullptr;
      for (llvm::BasicBlock &block : function) {
        if (index == 0 && &block != current) {
          continue;
        }
        if (index > 0 && block.getSinglePredecessor() != current) {
          continue;
        }
        for (llvm::Instruction &instruction : block) {
          auto *vaArg = llvm::dyn_cast<llvm::VAArgInst>(&instruction);
          if (vaArg == nullptr || used.count(vaArg) != 0) {
            continue;
          }
          std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
              frameSlot(vaArg->getPointerOperand());
          if (!slot || slot->first != frame ||
              slot->second != info->VaListOffset) {
            continue;
          }
          if (found != nullptr) {
            return 0;
          }
          found = vaArg;
        }
      }
      if (found == nullptr) {
        return 0;
      }
      ordered.push_back(found);
      used.insert(found);
      current = found->getParent();
    }
    if (ordered.size() != existingVaArgs.size()) {
      return 0;
    }
    previousBoundary = current;
  }

  const uint64_t overflowFieldOffset = info->VaListOffset + 8;
  const uint64_t rangeEnd = info->VaListOffset + VaListSize;
  std::vector<llvm::StoreInst *> overflowStores;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      std::optional<uint64_t> offset =
          frameOffsetInRange(store->getPointerOperand(), frame,
                             info->VaListOffset, rangeEnd);
      if (!offset.has_value()) {
        continue;
      }
      if (*offset != overflowFieldOffset) {
        return 0;
      }
      std::optional<int64_t> target =
          entryStackOffsetOfInteger(store->getValueOperand(),
                                    stackAddresses);
      if (!target.has_value() || *target < 16 || *target % 8 != 0) {
        return 0;
      }
      overflowStores.push_back(store);
      continue;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      if (frameOffsetInRange(load->getPointerOperand(), frame,
                             info->VaListOffset, rangeEnd)
              .has_value()) {
        return 0;
      }
    }
  }
  if (overflowStores.empty()) {
    return 0;
  }

  std::vector<UnrolledOverflowStep> steps;
  int64_t baseOffset = 0;
  bool peeledFirstStep = false;

  // C1：从最后一条既有 GP va_arg 的后继块开始，该块同时有 L0 与 S0。
  std::vector<UnrolledOverflowStep> c1Candidates;
  for (llvm::BasicBlock *successor : llvm::successors(previousBoundary)) {
    if (successor->getSinglePredecessor() != previousBoundary) {
      continue;
    }
    for (llvm::Instruction &instruction : *successor) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      if (store == nullptr) {
        continue;
      }
      std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
          frameSlot(store->getPointerOperand());
      if (!slot || slot->first != frame ||
          slot->second != overflowFieldOffset) {
        continue;
      }
      std::optional<int64_t> target =
          entryStackOffsetOfInteger(store->getValueOperand(),
                                    stackAddresses);
      if (!target.has_value() || *target < 16 || *target % 8 != 0) {
        continue;
      }
      int64_t candidateBase = *target - 8;
      if (info->FixedGp < 6 && candidateBase != 8) {
        continue;
      }
      if (neededGpVaArgs == 0 &&
          blockHasLowerEntryStackLoad(*vaStartCall->getParent(),
                                      candidateBase, stackAddresses)) {
        continue;
      }
      llvm::LoadInst *load = nullptr;
      if (!findLoadAtEntryStackOffset(*successor, candidateBase,
                                      stackAddresses, load)) {
        continue;
      }
      c1Candidates.push_back(
          UnrolledOverflowStep{successor, load, store});
    }
  }
  if (c1Candidates.size() > 1) {
    return 0;
  }
  if (c1Candidates.size() == 1) {
    steps.push_back(c1Candidates.front());
    baseOffset = *entryStackOffsetOfPointer(
        steps.front().Load->getPointerOperand(), stackAddresses);
  } else {
    // C2：va_start 块里剥离了第 0 步（该步的 va_list+8 写已被 va_start
    // 改写删除），L0 位于 va_start 之前。
    if (neededGpVaArgs != 0) {
      return 0;
    }
    std::vector<llvm::LoadInst *> firstLoads;
    for (llvm::Instruction &instruction :
         *vaStartCall->getParent()) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
      if (load == nullptr || !isFoldableVaArgLoadType(load->getType())) {
        continue;
      }
      std::optional<int64_t> offset =
          entryStackOffsetOfPointer(load->getPointerOperand(),
                                    stackAddresses);
      if (offset.has_value() && *offset >= 8 && *offset % 8 == 0) {
        firstLoads.push_back(load);
      }
    }
    if (firstLoads.size() != 1) {
      return 0;
    }
    llvm::LoadInst *firstLoad = firstLoads.front();
    baseOffset = *entryStackOffsetOfPointer(
        firstLoad->getPointerOperand(), stackAddresses);
    steps.push_back(
        UnrolledOverflowStep{vaStartCall->getParent(), firstLoad, nullptr});

    std::vector<UnrolledOverflowStep> secondCandidates;
    for (llvm::BasicBlock *successor :
         llvm::successors(vaStartCall->getParent())) {
      if (successor->getSinglePredecessor() !=
          vaStartCall->getParent()) {
        continue;
      }
      UnrolledOverflowStep step;
      if (matchUnrolledOverflowStep(
              *successor, frame, overflowFieldOffset, baseOffset + 8,
              baseOffset + 16, stackAddresses, step)) {
        secondCandidates.push_back(step);
      }
    }
    if (secondCandidates.size() != 1) {
      return 0;
    }
    steps.push_back(secondCandidates.front());
    peeledFirstStep = true;
  }

  // 单前驱链向后延伸：B_k 读 EntrySP + (base + 8k)，写 EntrySP + (base + 8(k+1))。
  uint64_t stepIndex = steps.size();
  while (true) {
    llvm::BasicBlock *previous = steps.back().Block;
    std::vector<UnrolledOverflowStep> candidates;
    for (llvm::BasicBlock *successor : llvm::successors(previous)) {
      if (successor->getSinglePredecessor() != previous) {
        continue;
      }
      UnrolledOverflowStep step;
      if (matchUnrolledOverflowStep(
              *successor, frame, overflowFieldOffset,
              baseOffset + static_cast<int64_t>(8 * stepIndex),
              baseOffset + static_cast<int64_t>(8 * (stepIndex + 1)),
              stackAddresses, step)) {
        candidates.push_back(step);
      }
    }
    if (candidates.empty()) {
      break;
    }
    if (candidates.size() != 1) {
      return 0;
    }
    steps.push_back(candidates.front());
    ++stepIndex;
  }

  std::set<llvm::StoreInst *> chainStores;
  std::set<llvm::LoadInst *> chainLoads;
  for (const UnrolledOverflowStep &step : steps) {
    if (step.Store != nullptr) {
      chainStores.insert(step.Store);
    }
    chainLoads.insert(step.Load);
  }
  for (llvm::StoreInst *store : overflowStores) {
    if (chainStores.count(store) == 0) {
      return 0;
    }
  }
  if (chainStores.size() != overflowStores.size()) {
    return 0;
  }
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr) {
      continue;
    }
    std::optional<int64_t> offset =
        entryStackOffsetOfPointer(load->getPointerOperand(),
                                  stackAddresses);
    if (offset.has_value() && *offset >= baseOffset &&
        chainLoads.count(load) == 0) {
      return 0;
    }
  }

  if (peeledFirstStep) {
    llvm::LoadInst *firstLoad = steps.front().Load;
    if (firstLoad->comesBefore(vaStartCall)) {
      for (llvm::Instruction *instruction = firstLoad->getNextNode();
           instruction != nullptr && instruction != vaStartCall;
           instruction = instruction->getNextNode()) {
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(instruction)) {
          if (frameOffsetInRange(store->getPointerOperand(), frame,
                                 info->VaListOffset, rangeEnd)
                  .has_value()) {
            return 0;
          }
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(instruction)) {
          const llvm::Function *callee = call->getCalledFunction();
          if (callee == nullptr ||
              !callee->getName().starts_with("llvm.dbg.")) {
            return 0;
          }
        }
      }
      vaStartCall->moveBefore(firstLoad->getIterator());
    }
  }

  for (const UnrolledOverflowStep &step : steps) {
    llvm::IRBuilder<> builder(step.Load);
    llvm::Value *vaList = apPtr;
    if (!vaList->getType()->isPointerTy()) {
      vaList = builder.CreateIntToPtr(
          vaList, llvm::PointerType::get(function.getContext(), 0),
          "notdec.va_arg.ap");
    }
    llvm::Value *value =
        builder.CreateVAArg(vaList, step.Load->getType(), "notdec.va_arg");
    step.Load->replaceAllUsesWith(value);
    step.Load->eraseFromParent();
    if (step.Store != nullptr && step.Store->getParent() != nullptr) {
      step.Store->eraseFromParent();
    }
  }
  return steps.size();
}

} // namespace

uint64_t foldManualVaArgSequences(llvm::Module &module) {
  uint64_t folded = 0;
  // 24B va_list 菱形折叠只适用于 SysV；Win64 的 va_list 是 8B 指针。
  // 手写单测可能不带模块 ABI metadata，缺失时保持旧行为。
  if (std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module);
      abi && !isX86_64SysVAbi(*abi)) {
    return 0;
  }
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    if (nativeVarArgInfo(function).has_value()) {
      uint64_t local = foldRegisterPromotedVaArgLoops(function);
      if (local == 0) {
        local = foldUnrolledOverflowVaArgChains(function);
      }
      if (local > 0) {
        folded += local;
      }
    }
    std::vector<llvm::BranchInst *> branches;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&inst)) {
        if (branch->isConditional()) {
          branches.push_back(branch);
        }
      }
    }
    for (llvm::BranchInst *branch : branches) {
      if (branch->getParent() == nullptr) {
        continue;
      }
      std::optional<ManualVaArg> match = matchManualVaArg(*branch);
      if (!match.has_value()) {
        continue;
      }
      llvm::IRBuilder<> builder(branch);
      llvm::Value *vaList = match->VaList;
      if (!vaList->getType()->isPointerTy()) {
        vaList = builder.CreateIntToPtr(
            vaList, llvm::PointerType::get(function.getContext(), 0),
            "notdec.va_arg.ap");
      }
      llvm::Value *value =
          builder.CreateVAArg(vaList, match->ValueType, "notdec.va_arg");
      match->Phi->replaceAllUsesWith(value);
      match->Phi->eraseFromParent();
      builder.CreateBr(match->Join);
      branch->eraseFromParent();
      match->Reg->eraseFromParent();
      match->Stack->eraseFromParent();
      ++folded;
    }
  }
  return folded;
}

} // namespace notdec::bin2llvm
