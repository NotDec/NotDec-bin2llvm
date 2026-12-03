#include "notdec-bin2llvm/passes/vararg/NativeVarArgRewrite.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

#include <array>
#include <iterator>
#include <map>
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
  llvm::AllocaInst *Frame = nullptr;
  uint64_t Offset = 0;
  llvm::Instruction *Store = nullptr;
  llvm::Instruction *Source = nullptr;
};

struct I32Store {
  llvm::AllocaInst *Frame = nullptr;
  uint64_t Offset = 0;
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

struct FunctionPlan {
  llvm::Function *Function = nullptr;
  NativeVarArgInfo Info;
  llvm::AllocaInst *Frame = nullptr;
  std::vector<SaveStore> GpSaves;
  std::vector<SaveStore> XmmSaves;
  std::vector<VaListWindow> VaListWindows;
  std::vector<llvm::Instruction *> AlTestInstructions;
};

// reg_save_area 的 i64 值必须是 ptrtoint(frame + SaveAreaOffset)，允许经过
// 同块一次临时寄存器 store/load 中转（lift 里常见 store @RAX; load @RAX）。
// 只要同块同指针出现第二个候选 store 就保守放弃，不做内存数据流推断。
bool matchesFrameAddressInteger(llvm::Value *value, llvm::BasicBlock *block,
                                llvm::AllocaInst *frame, uint64_t offset) {
  value = stripValueCasts(value);
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    if (!isRegisterGlobal(load->getPointerOperand())) {
      return false;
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
        return false;
      }
      uniqueStore = store;
    }
    if (uniqueStore == nullptr) {
      return false;
    }
    value = stripValueCasts(uniqueStore->getValueOperand());
  }
  std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot = frameSlot(value);
  return slot.has_value() && slot->first == frame && slot->second == offset;
}

// 纯整型 SysV va_start 序言（GCC 在 cfun->va_list_fpr_size == 0 时省略
// XMM 保存区、AL 守卫和死的 fp_offset=48 写）的精确三元组匹配：
//   gp_offset          = store i32 8*k    到 frame + vaOff
//   overflow_arg_area  = store i64 EntrySP+8 到 frame + vaOff + 8
//   reg_save_area      = store i64 ptrtoint(frame + SaveAreaOffset)
//                                       到 frame + vaOff + 16
// 同一基本块、同一 24 字节槽内必须恰好只有这 3 条 store，且 GP 保存槽连续覆盖
// [k..5]。任何一项不完整都整体放弃（返回 false），绝不半匹配。
bool matchIntegerOnlyPrologue(llvm::Function &function, FunctionPlan &plan,
                              const std::vector<I32Store> &i32Stores,
                              uint64_t &fixedGp,
                              std::vector<VaListWindow> &windows) {
  if (plan.Frame == nullptr || plan.GpSaves.size() < 2) {
    return false;
  }
  const int firstIdx = plan.GpSaves.front().Index;
  if (firstIdx < 0 || plan.GpSaves.back().Index != 5) {
    return false;
  }
  for (size_t index = 0; index < plan.GpSaves.size(); ++index) {
    if (plan.GpSaves[index].Index != firstIdx + static_cast<int>(index)) {
      return false;
    }
  }
  const uint64_t gpOffsetValue = static_cast<uint64_t>(8 * firstIdx);
  llvm::Module *module = function.getParent();
  if (module == nullptr) {
    return false;
  }
  llvm::GlobalVariable *stackPointer =
      findNativeStackPointerGlobal(*module, "RSP");
  if (stackPointer == nullptr) {
    return false;
  }

  // NativeStackAddressAnalysis 只在结构上找到候选三元组后才构建：它把
  // add(load @RSP, 8) 以及 stack-frame-rewrite 之后的 add(RSP_after_sub,
  // frameSize+8) 统一解析成 EntryStackPointer + 8。
  std::optional<NativeStackAddressAnalysis> stackAddresses;
  std::vector<VaListWindow> matched;
  for (const I32Store &gp : i32Stores) {
    if (gp.Value != gpOffsetValue || gp.Store->getParent() == nullptr) {
      continue;
    }
    llvm::BasicBlock *block = gp.Store->getParent();
    std::vector<llvm::StoreInst *> fieldStores;
    for (llvm::Instruction &inst : *block) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
          frameSlot(store->getPointerOperand());
      if (!slot || slot->first != plan.Frame || slot->second < gp.Offset ||
          slot->second >= gp.Offset + VaListSize) {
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
      std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
          frameSlot(store->getPointerOperand());
      if (!slot) {
        unexpected = true;
        break;
      }
      const uint64_t offset = slot->second;
      if (offset == gp.Offset) {
        if (store != gp.Store) {
          unexpected = true;
          break;
        }
        continue;
      }
      if (offset == gp.Offset + 8 &&
          store->getValueOperand()->getType()->isIntegerTy(64)) {
        overflowStore = store;
        continue;
      }
      if (offset == gp.Offset + 16 &&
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
    if (!matchesFrameAddressInteger(regSaveStore->getValueOperand(), block,
                                    plan.Frame, plan.Info.SaveAreaOffset)) {
      continue;
    }
    if (!stackAddresses.has_value()) {
      stackAddresses.emplace(function, stackPointer, "RSP");
    }
    std::optional<NativeStackAddress> overflow =
        stackAddresses->addressForIntegerValue(
            overflowStore->getValueOperand());
    if (!overflow ||
        overflow->Kind != NativeStackAddressKind::EntryStackPointer ||
        overflow->Offset != 8) {
      continue;
    }
    bool duplicate = false;
    for (const VaListWindow &existing : matched) {
      if (existing.Block == block && existing.GpOffset == gp.Offset) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      continue;
    }
    VaListWindow window;
    window.Block = block;
    window.GpOffset = gp.Offset;
    window.IntegerOnly = true;
    window.GpStores.push_back(gp.Store);
    window.FieldStores = {gp.Store, overflowStore, regSaveStore};
    matched.push_back(std::move(window));
  }
  if (matched.empty()) {
    return false;
  }
  fixedGp = static_cast<uint64_t>(firstIdx);
  windows = std::move(matched);
  return true;
}


// 一个 GP 变参寄存器都没保存（fixed_gp=6：6 个 GP 参数寄存器全是固定参数）时的
// 保存区 base 反推。编译器把 XMMk 存在 base+48+16k（LowerVASTART 的布局），所以
// 每个 XMM 保存候选都能独立算出一个 base，全部一致、且落在同一个帧上才认。
// 这里只负责"候选自洽"；保存区本身的校验仍交给后面的 FP 区间检查（区间内每个
// store 都必须是对应槽位的 XMM 保存）。
// 另外要求 GP 区 [base, base+48) 一个 store 都没有：既然一个 GP 变参寄存器都没
// 保存，编译器不会写那 48 字节；有写操作说明这段自洽的 XMM 组不是变参保存区。
bool deriveSaveAreaFromXmmSaves(llvm::Function &function, FunctionPlan &plan) {
  std::optional<uint64_t> base;
  llvm::AllocaInst *frame = nullptr;
  uint64_t candidates = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    auto *read = llvm::dyn_cast<llvm::CallBase>(
        stripValueCasts(store->getValueOperand()));
    std::optional<NativeRegisterPartialReadInfo> partial =
        read == nullptr ? std::nullopt : parseNativeRegisterPartialRead(*read);
    if (!partial || partial->Global == nullptr || partial->ReadWidth != 128) {
      continue;
    }
    int index = floatArgIndex(partial->Global->getName());
    if (index < 0) {
      continue;
    }
    std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
        frameSlot(store->getPointerOperand());
    if (!slot) {
      continue;
    }
    uint64_t fieldOffset = GpSaveAreaSize + 16 * static_cast<uint64_t>(index);
    if (slot->second < fieldOffset) {
      continue;
    }
    uint64_t candidate = slot->second - fieldOffset;
    if (base.has_value()) {
      if (*base != candidate || frame != slot->first) {
        return false;
      }
    } else {
      base = candidate;
      frame = slot->first;
    }
    ++candidates;
  }
  if (!base.has_value() || candidates < 2) {
    return false;
  }
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
        frameSlot(store->getPointerOperand());
    if (!slot || slot->first != frame || slot->second < *base ||
        slot->second >= *base + GpSaveAreaSize) {
      continue;
    }
    return false;
  }
  plan.Frame = frame;
  plan.Info.SaveAreaOffset = *base;
  plan.Info.SavedRegisters.clear();
  return true;
}

std::optional<FunctionPlan> analyzeFunction(llvm::Function &function) {
  FunctionPlan plan;
  plan.Function = &function;

  // 1) GP 保存区：load @REG + store 到帧槽，值只能有这一个使用者。
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr ||
        !store->getValueOperand()->getType()->isIntegerTy(64)) {
      continue;
    }
    auto *load = llvm::dyn_cast<llvm::LoadInst>(
        stripValueCasts(store->getValueOperand()));
    if (load == nullptr || !load->hasOneUse() ||
        !isRegisterGlobal(load->getPointerOperand())) {
      continue;
    }
    const auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        load->getPointerOperand()->stripPointerCasts());
    int index = gpArgIndex(global->getName());
    if (index < 0) {
      continue;
    }
    std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
        frameSlot(store->getPointerOperand());
    if (!slot) {
      continue;
    }
    plan.GpSaves.push_back(
        SaveStore{index, slot->first, slot->second, store, load});
  }
  {
    // 函数里往往还有同寄存器的普通 spill（把入口值再存到自己的局部变量），它们
    // 不满足 base + 8*index。旧实现要求所有 save 共用一个 base，混进这种 spill 就整
    // 函数放弃（hi_sdscatfmt 就是这样漏掉的）。改成按 (帧, base) 分组，取最大的
    // 一致子集作为 va_start 保存区；组内下标重复说明不是保存区。
    // 只按 base 分组（不额外要求同一 alloca）：旧实现就是跨帧比较 offset 的，
    // 收紧到单帧会让一部分本来能识别的函数退化。
    std::map<int64_t, std::vector<SaveStore>> groups;
    for (const SaveStore &save : plan.GpSaves) {
      int64_t candidate =
          static_cast<int64_t>(save.Offset) - 8 * save.Index;
      groups[candidate].push_back(save);
    }
    const std::vector<SaveStore> *best = nullptr;
    for (const auto &[key, saves] : groups) {
      if (key < 0) {
        continue;
      }
      std::set<int> indices;
      bool unique = true;
      for (const SaveStore &save : saves) {
        if (!indices.insert(save.Index).second) {
          unique = false;
          break;
        }
      }
      if (!unique) {
        continue;
      }
      if (best == nullptr || saves.size() > best->size()) {
        best = &saves;
      }
    }
    if (best == nullptr || best->empty()) {
      // 一个 GP 变参寄存器都没保存：fixed_gp=6 的形态（6 个 GP 参数寄存器全是
      // 固定参数），序言只保存 XMM。base 从 XMM 保存组反推，见 helper。
      if (!deriveSaveAreaFromXmmSaves(function, plan)) {
        return std::nullopt;
      }
    } else {
      plan.GpSaves = *best;
      int64_t base = static_cast<int64_t>(plan.GpSaves.front().Offset) -
                     8 * plan.GpSaves.front().Index;
      plan.Info.SaveAreaOffset = static_cast<uint64_t>(base);
      plan.Frame = plan.GpSaves.front().Frame;
      std::string saved;
      for (const SaveStore &save : plan.GpSaves) {
        if (!saved.empty()) {
          saved += ",";
        }
        saved += GpArgOrder[save.Index].str();
      }
      plan.Info.SavedRegisters = saved;
    }
  }

  // 2) va_list 初始化：同一帧上相邻 4 字节的 i32 对（gp_offset=8k, fp_offset=48）。
  std::vector<I32Store> i32Stores;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr || !store->getValueOperand()->getType()->isIntegerTy(32)) {
      continue;
    }
    auto *constant =
        llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    if (constant == nullptr) {
      continue;
    }
    std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
        frameSlot(store->getPointerOperand());
    if (!slot || slot->first != plan.Frame) {
      continue;
    }
    i32Stores.push_back(I32Store{slot->first, slot->second,
                                 constant->getZExtValue(), store});
  }
  std::optional<uint64_t> fixedGp;
  std::vector<VaListWindow> vaListWindows;
  for (const I32Store &fp : i32Stores) {
    if (fp.Value != FpOffsetBase) {
      continue;
    }
    for (const I32Store &gp : i32Stores) {
      if (gp.Offset + 4 != fp.Offset || gp.Value % 8 != 0 ||
          gp.Value > GpSaveAreaSize) {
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
            existing.GpOffset == gp.Offset) {
          window = &existing;
          break;
        }
      }
      if (window == nullptr) {
        vaListWindows.push_back(
            VaListWindow{gp.Store->getParent(), gp.Offset, {}, {}});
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
  // 主路径（fp_offset=48 + XMM 保存区 + AL 守卫）没有任何窗口时，才尝试
  // GCC 纯整型序言：它没有 fp_offset，也没有 AL 测试，只能靠精确三元组 + 连续
  // GP 保存槽确认。主路径命中时这里完全不介入，行为保持不变。
  bool integerOnlyPrologue = false;
  if (!fixedGp.has_value()) {
    if (!vaListWindows.empty()) {
      return std::nullopt;
    }
    uint64_t integerOnlyFixedGp = 0;
    if (!matchIntegerOnlyPrologue(function, plan, i32Stores,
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
  if (plan.GpSaves.empty() && plan.Info.FixedGp != 6) {
    return std::nullopt;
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
  uint64_t fpBase = plan.Info.SaveAreaOffset + GpSaveAreaSize;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
        frameSlot(store->getPointerOperand());
    if (!slot || slot->first != plan.Frame || slot->second < fpBase ||
        slot->second >= fpBase + FpSaveAreaSize) {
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
    if (slot->second != fpBase + 16 * static_cast<uint64_t>(index)) {
      return std::nullopt;
    }
    plan.XmmSaves.push_back(
        SaveStore{index, slot->first, slot->second, store, read});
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
    std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
        frameSlot(store->getPointerOperand());
    if (!slot || slot->first != plan.Frame) {
      continue;
    }
    uint64_t offset = slot->second;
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
      std::optional<std::pair<llvm::AllocaInst *, uint64_t>> slot =
          frameSlot(storeInst->getPointerOperand());
      if (!slot || slot->second != window.GpOffset + 16) {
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
  return name == "RAX" || name == "RCX" || name == "RDX" || name == "RSI" ||
         name == "RDI" || name == "R8" || name == "R9" || name == "R10" ||
         name == "R11";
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
        return ScratchScanResult::Safe;
      }
      continue;
    }
    if (llvm::isa<llvm::ReturnInst>(inst)) {
      // RAX 是返回值寄存器，值可能被返回给调用者，必须保守保留。
      return regGlobal.getName() == "RAX" ? ScratchScanResult::Unsafe
                                          : ScratchScanResult::Safe;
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
      // 窗口的第一个点保持旧行为：插在该窗口最早的字段 store 前。
      llvm::Instruction *insertBefore =
          index == 0 ? window.FieldStores.front() : gpStore;
      llvm::IRBuilder<> builder(insertBefore);
      builder.CreateCall(
          vaStart, {llvm::cast<llvm::StoreInst>(gpStore)->getPointerOperand()});
      ++summary.VaStartCallsInserted;
    }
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

} // namespace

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
  for (llvm::Function &function : module) {
    if (function.isDeclaration() ||
        function.getName().starts_with("notdec.") ||
        function.getName().starts_with("llvm.")) {
      continue;
    }
    ++summary.FunctionsSeen;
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

} // namespace

uint64_t foldManualVaArgSequences(llvm::Module &module) {
  uint64_t folded = 0;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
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
