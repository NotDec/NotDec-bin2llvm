#include "notdec-bin2llvm/core/NativePipeline.h"
#include "notdec-bin2llvm/core/NativePipelineSpec.h"
#include "notdec-bin2llvm/link/NativeAddressResolver.h"
#include "notdec-bin2llvm/passes/rodata/NativeJumpTableSwitchIndex.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace notdec::bin2llvm;

bool expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
  }
  return condition;
}

void putBytes(std::vector<uint8_t> &buffer, uint64_t segmentStart,
              uint64_t address, llvm::ArrayRef<uint8_t> bytes) {
  const size_t offset = static_cast<size_t>(address - segmentStart);
  std::copy(bytes.begin(), bytes.end(), buffer.begin() + offset);
}

void putU32(std::vector<uint8_t> &buffer, uint64_t segmentStart,
            uint64_t address, uint32_t value) {
  uint8_t bytes[4] = {
      static_cast<uint8_t>(value & 0xff),
      static_cast<uint8_t>((value >> 8) & 0xff),
      static_cast<uint8_t>((value >> 16) & 0xff),
      static_cast<uint8_t>((value >> 24) & 0xff),
  };
  putBytes(buffer, segmentStart, address, llvm::ArrayRef<uint8_t>(bytes, 4));
}

void putU64(std::vector<uint8_t> &buffer, uint64_t segmentStart,
            uint64_t address, uint64_t value) {
  uint8_t bytes[8] = {
      static_cast<uint8_t>(value & 0xff),
      static_cast<uint8_t>((value >> 8) & 0xff),
      static_cast<uint8_t>((value >> 16) & 0xff),
      static_cast<uint8_t>((value >> 24) & 0xff),
      static_cast<uint8_t>((value >> 32) & 0xff),
      static_cast<uint8_t>((value >> 40) & 0xff),
      static_cast<uint8_t>((value >> 48) & 0xff),
      static_cast<uint8_t>((value >> 56) & 0xff),
  };
  putBytes(buffer, segmentStart, address, llvm::ArrayRef<uint8_t>(bytes, 8));
}

bool verifyModule(llvm::Module &module, const std::string &label) {
  std::string error;
  llvm::raw_string_ostream stream(error);
  const bool broken = llvm::verifyModule(module, &stream);
  stream.flush();
  return expect(!broken, label + " verifies: " + error);
}

bool verifyLlvmFunction(llvm::Function *function, const std::string &label) {
  std::string error;
  llvm::raw_string_ostream stream(error);
  const bool broken = llvm::verifyFunction(*function, &stream);
  stream.flush();
  return expect(!broken, label + " function verifies: " + error);
}

unsigned countSwitchEdges(llvm::SwitchInst *switchInst,
                          llvm::BasicBlock *destination) {
  unsigned count = 0;
  if (switchInst->getDefaultDest() == destination) {
    ++count;
  }
  for (auto &caseHandle : switchInst->cases()) {
    if (caseHandle.getCaseSuccessor() == destination) {
      ++count;
    }
  }
  return count;
}

unsigned countPhiIncomingFrom(llvm::PHINode *phi,
                              llvm::BasicBlock *predecessor) {
  if (phi == nullptr) {
    return 0;
  }
  unsigned count = 0;
  for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
    if (phi->getIncomingBlock(index) == predecessor) {
      ++count;
    }
  }
  return count;
}

llvm::LoadInst *findLoad(llvm::Function *function) {
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      return load;
    }
  }
  return nullptr;
}

llvm::SwitchInst *findSwitch(llvm::BasicBlock *block) {
  if (block == nullptr) {
    return nullptr;
  }
  return llvm::dyn_cast<llvm::SwitchInst>(block->getTerminator());
}

void setupStandardResolver(NativeAddressResolver &resolver,
                           llvm::ArrayRef<uint32_t> entries) {
  constexpr uint64_t SegmentStart = 0x5000;
  constexpr uint64_t TableVA = 0x5040;
  std::vector<uint8_t> bytes(0x100, 0);
  for (size_t index = 0; index < entries.size(); ++index) {
    putU32(bytes, SegmentStart, TableVA + index * 4, entries[index]);
  }
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(SegmentStart, bytes);
  resolver.addImmutableDataRange(SegmentStart, bytes.size());
}

enum class StandardGuard { None, UltTrue, UltFalse };

struct StandardInfo {
  llvm::Function *Function = nullptr;
  llvm::BasicBlock *Entry = nullptr;
  llvm::BasicBlock *SwitchBlock = nullptr;
  llvm::BasicBlock *Out = nullptr;
  llvm::BasicBlock *A = nullptr;
  llvm::BasicBlock *B = nullptr;
  llvm::BasicBlock *C = nullptr;
  llvm::BasicBlock *Trap = nullptr;
  llvm::Value *Index = nullptr;
  llvm::LoadInst *Load = nullptr;
  llvm::SwitchInst *Switch = nullptr;
};

StandardInfo buildStandardFunction(llvm::LLVMContext &context,
                                   llvm::Module &module,
                                   StandardGuard guard, bool liveSink) {
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Function *sink = nullptr;
  if (liveSink) {
    sink = module.getFunction("sink");
    if (sink == nullptr) {
      sink = llvm::Function::Create(
          llvm::FunctionType::get(voidTy, {i32}, false),
          llvm::GlobalValue::ExternalLinkage, "sink", module);
    }
  }
  auto *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i32}, false),
      llvm::GlobalValue::InternalLinkage, "standard_fn", module);
  StandardInfo info;
  info.Function = function;
  info.Entry = llvm::BasicBlock::Create(context, "entry", function);
  info.SwitchBlock = llvm::BasicBlock::Create(context, "sw", function);
  info.Out = llvm::BasicBlock::Create(context, "out", function);
  info.A = llvm::BasicBlock::Create(context, "case_a", function);
  info.B = llvm::BasicBlock::Create(context, "case_b", function);
  info.C = llvm::BasicBlock::Create(context, "case_c", function);
  info.Trap = llvm::BasicBlock::Create(context, "trap", function);

  llvm::IRBuilder<> builder(context);
  builder.SetInsertPoint(info.Entry);
  llvm::Value *index = function->getArg(0);
  info.Index = index;
  if (guard == StandardGuard::None) {
    builder.CreateBr(info.SwitchBlock);
  } else {
    llvm::Value *inBounds = builder.CreateICmpULT(
        index, llvm::ConstantInt::get(i32, 4), "inbounds");
    if (guard == StandardGuard::UltTrue) {
      builder.CreateCondBr(inBounds, info.SwitchBlock, info.Out);
    } else {
      builder.CreateCondBr(inBounds, info.Out, info.SwitchBlock);
    }
  }

  builder.SetInsertPoint(info.SwitchBlock);
  llvm::Value *index64 = builder.CreateZExt(index, i64, "idx64");
  llvm::Value *scaled = builder.CreateShl(
      index64, llvm::ConstantInt::get(i64, 2), "off");
  llvm::Value *address = builder.CreateAdd(
      scaled, llvm::ConstantInt::get(i64, 0x5040), "addr");
  llvm::Value *pointer = builder.CreateIntToPtr(address, ptrTy, "ptr");
  auto *load = builder.CreateLoad(i32, pointer, "val");
  info.Load = load;
  if (liveSink) {
    builder.CreateCall(sink, {load});
  }
  auto *switchInst = builder.CreateSwitch(load, info.Trap, 3);
  switchInst->addCase(llvm::ConstantInt::get(i32, 100), info.A);
  switchInst->addCase(llvm::ConstantInt::get(i32, 200), info.B);
  switchInst->addCase(llvm::ConstantInt::get(i32, 300), info.C);
  info.Switch = switchInst;

  for (llvm::BasicBlock *block :
       {info.Out, info.A, info.B, info.C, info.Trap}) {
    builder.SetInsertPoint(block);
    builder.CreateRetVoid();
  }
  return info;
}

bool checkStandardCases(llvm::SwitchInst *switchInst, llvm::BasicBlock *a,
                        llvm::BasicBlock *b, llvm::BasicBlock *c) {
  bool ok = true;
  bool sawB = false;
  bool sawC = false;
  for (auto &caseHandle : switchInst->cases()) {
    const uint64_t value = caseHandle.getCaseValue()->getZExtValue();
    llvm::BasicBlock *destination = caseHandle.getCaseSuccessor();
    if (value == 1) {
      sawB |= destination == b;
      ok &= expect(destination == b, "case 1 goes to B");
    } else if (value == 3) {
      sawC |= destination == c;
      ok &= expect(destination == c, "case 3 goes to C");
    } else {
      ok &= expect(false, "unexpected case value " + std::to_string(value));
    }
  }
  ok &= expect(sawB, "case 1 present");
  ok &= expect(sawC, "case 3 present");
  (void)a;
  return ok;
}

bool testStandardBoundAndDeadCleanup() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("jumptable-standard", context);
  module.setDataLayout("e-p:64:64");
  NativeAddressResolver resolver;
  const uint32_t entries[] = {100, 200, 100, 300};
  setupStandardResolver(resolver, entries);
  StandardInfo info =
      buildStandardFunction(context, module, StandardGuard::UltTrue, false);

  NativeJumpTableSwitchIndexOptions options;
  options.Resolver = &resolver;
  NativeJumpTableSwitchIndexSummary summary =
      runNativeJumpTableSwitchIndex(module, options);

  ok &= expect(summary.SwitchesRewritten == 1,
               "standard switch rewritten once");
  ok &= expect(summary.TableEntriesRead == 4,
               "standard read four table entries");
  ok &= expect(summary.CasesEmitted == 2,
               "standard emitted two non-default cases");
  ok &= verifyModule(module, "standard");

  llvm::SwitchInst *rewritten = findSwitch(info.SwitchBlock);
  ok &= expect(rewritten != nullptr, "standard switch still exists");
  if (rewritten != nullptr) {
    ok &= expect(rewritten->getCondition() == info.Index,
                 "standard switch condition is the index");
    ok &= expect(rewritten->getDefaultDest() == info.A,
                 "standard most frequent destination becomes default");
    ok &= expect(rewritten->getNumCases() == 2,
                 "standard switch has two cases");
    ok &= checkStandardCases(rewritten, info.A, info.B, info.C);
  }
  ok &= expect(info.Load->getParent() == nullptr,
               "standard dead table load erased");
  ok &= expect(findLoad(info.Function) == nullptr,
               "standard function has no loads left");
  ok &= expect(info.SwitchBlock->size() == 1,
               "standard switch block contains only the switch");
  return ok;
}

bool testFortuneFoldedGuard() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("jumptable-fortune", context);
  module.setDataLayout("e-p:64:64");
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *ptrTy = llvm::PointerType::get(context, 0);

  constexpr uint64_t SegmentStart = 0x6000;
  constexpr uint64_t SegmentSize = 0x800;
  constexpr uint64_t TableVA = 25560;
  constexpr int32_t InvalidOffset = -13530;
  const std::set<int> validChars = {
      97, 99, 101, 102, 105, 108, 109, 110, 111, 115, 117, 118, 119};

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  std::vector<uint8_t> bytes(SegmentSize, 0);
  auto *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i32}, false),
      llvm::GlobalValue::InternalLinkage, "main", module);
  function->getArg(0)->setName("ch");
  std::vector<std::pair<int32_t, llvm::BasicBlock *>> cases;
  std::map<int, llvm::BasicBlock *> caseBlocks;

  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *bb2866 =
      llvm::BasicBlock::Create(context, "bb_2866", function);
  llvm::BasicBlock *bb2872 =
      llvm::BasicBlock::Create(context, "bb_2872", function);
  llvm::BasicBlock *bb2efe =
      llvm::BasicBlock::Create(context, "bb_2efe", function);
  llvm::BasicBlock *trap =
      llvm::BasicBlock::Create(context, "native_indirect_default_2872",
                               function);
  int32_t nextValue = -15196;
  for (int ascii = 97; ascii <= 119; ++ascii) {
    const int index = ascii - 97;
    if (validChars.count(ascii) != 0) {
      llvm::BasicBlock *caseBlock = llvm::BasicBlock::Create(
          context, "bb_case_" + std::to_string(ascii), function);
      caseBlocks[ascii] = caseBlock;
      putU32(bytes, SegmentStart, TableVA + index * 4,
             static_cast<uint32_t>(nextValue));
      cases.emplace_back(nextValue, caseBlock);
      nextValue -= 10;
    } else {
      putU32(bytes, SegmentStart, TableVA + index * 4,
             static_cast<uint32_t>(InvalidOffset));
    }
  }
  resolver.addReadOnlyMemorySegment(SegmentStart, bytes);
  resolver.addImmutableDataRange(SegmentStart, bytes.size());

  llvm::IRBuilder<> builder(context);
  builder.SetInsertPoint(entry);
  builder.CreateBr(bb2866);
  builder.SetInsertPoint(bb2866);
  llvm::Value *shifted = builder.CreateAdd(
      function->getArg(0), llvm::ConstantInt::getSigned(i32, -120), "3");
  llvm::Value *outside = builder.CreateICmpULT(
      shifted, llvm::ConstantInt::getSigned(i32, -23), "4");
  builder.CreateCondBr(outside, bb2efe, bb2872);
  builder.SetInsertPoint(bb2872);
  llvm::Value *index = builder.CreateAdd(
      function->getArg(0), llvm::ConstantInt::getSigned(i32, -97), "idx");
  llvm::Value *index64 = builder.CreateZExt(index, i64, "idx64");
  llvm::Value *scaled = builder.CreateShl(
      index64, llvm::ConstantInt::get(i64, 2), "off");
  llvm::Value *address = builder.CreateAdd(
      scaled, llvm::ConstantInt::get(i64, TableVA), "addr");
  llvm::Value *pointer = builder.CreateIntToPtr(address, ptrTy, "ptr");
  auto *load = builder.CreateLoad(i32, pointer, "val");
  load->setAlignment(llvm::Align(1));
  auto *switchInst = builder.CreateSwitch(load, trap, cases.size());
  for (const auto &[value, block] : cases) {
    switchInst->addCase(
        llvm::ConstantInt::get(i32, static_cast<uint32_t>(value)), block);
  }
  switchInst->addCase(
      llvm::ConstantInt::get(i32,
                             static_cast<uint32_t>(InvalidOffset)),
      bb2efe);

  builder.SetInsertPoint(bb2efe);
  builder.CreateRetVoid();
  builder.SetInsertPoint(trap);
  builder.CreateRetVoid();
  for (int ascii : validChars) {
    builder.SetInsertPoint(caseBlocks[ascii]);
    builder.CreateRetVoid();
  }

  NativeJumpTableSwitchIndexOptions options;
  options.Resolver = &resolver;
  NativeJumpTableSwitchIndexSummary summary =
      runNativeJumpTableSwitchIndex(module, options);
  ok &= expect(summary.SwitchesRewritten == 1,
               "fortune switch rewritten once");
  ok &= expect(summary.TableEntriesRead == 23,
               "fortune read 23 table entries");
  ok &= expect(summary.CasesEmitted == 13,
               "fortune emitted 13 valid-option cases");
  ok &= verifyModule(module, "fortune");

  llvm::SwitchInst *rewritten = findSwitch(bb2872);
  ok &= expect(rewritten != nullptr, "fortune switch exists");
  if (rewritten != nullptr) {
    ok &= expect(rewritten->getCondition() == function->getArg(0),
                 "fortune switch condition is getopt char argument");
    ok &= expect(rewritten->getDefaultDest() == bb2efe,
                 "fortune invalid-option destination becomes default");
    ok &= expect(rewritten->getNumCases() == 13,
                 "fortune switch has 13 cases");
    std::set<uint64_t> seen;
    for (auto &caseHandle : rewritten->cases()) {
      const uint64_t value = caseHandle.getCaseValue()->getZExtValue();
      seen.insert(value);
      const int ascii = static_cast<int>(value);
      ok &= expect(validChars.count(ascii) != 0,
                   "fortune case is a valid option char");
      auto found = caseBlocks.find(ascii);
      ok &= expect(found != caseBlocks.end() &&
                       caseHandle.getCaseSuccessor() == found->second,
                   "fortune case maps to the expected destination");
    }
    ok &= expect(seen.size() == 13, "fortune case values are unique");
    ok &= expect(seen.count(97) == 1 && seen.count(99) == 1 &&
                     seen.count(101) == 1 && seen.count(102) == 1 &&
                     seen.count(105) == 1 && seen.count(108) == 1 &&
                     seen.count(109) == 1 && seen.count(110) == 1 &&
                     seen.count(111) == 1 && seen.count(115) == 1 &&
                     seen.count(117) == 1 && seen.count(118) == 1 &&
                     seen.count(119) == 1,
                 "fortune case set is the exact ASCII option set");
  }
  ok &= expect(load->getParent() == nullptr,
               "fortune dead table load erased");
  ok &= expect(findLoad(function) == nullptr,
               "fortune function has no loads left");
  ok &= expect(bb2872->size() == 1,
               "fortune switch block contains only the switch");
  ok &= expect(bb2866->size() == 3,
               "fortune guard block keeps add/icmp/branch");
  return ok;
}

bool testNoDominatingGuardNotRewritten() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("jumptable-noguard", context);
  module.setDataLayout("e-p:64:64");
  NativeAddressResolver resolver;
  const uint32_t entries[] = {100, 200, 100, 300};
  setupStandardResolver(resolver, entries);
  StandardInfo info =
      buildStandardFunction(context, module, StandardGuard::None, false);

  NativeJumpTableSwitchIndexOptions options;
  options.Resolver = &resolver;
  NativeJumpTableSwitchIndexSummary summary =
      runNativeJumpTableSwitchIndex(module, options);
  ok &= expect(summary.SwitchesRewritten == 0,
               "unconditional guard does not rewrite");
  llvm::SwitchInst *switchInst = findSwitch(info.SwitchBlock);
  ok &= expect(switchInst != nullptr &&
                   switchInst->getCondition() == info.Load,
               "switch condition stays on table load");
  ok &= expect(info.Load->getParent() != nullptr,
               "dead table load is preserved without guard");
  ok &= expect(info.SwitchBlock->size() == 6,
               "jump table chain is preserved without guard");
  ok &= verifyModule(module, "no-guard");
  return ok;
}

bool testWrongGuardEdgeNotRewritten() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("jumptable-wrong-edge", context);
  module.setDataLayout("e-p:64:64");
  NativeAddressResolver resolver;
  const uint32_t entries[] = {100, 200, 100, 300};
  setupStandardResolver(resolver, entries);
  StandardInfo info =
      buildStandardFunction(context, module, StandardGuard::UltFalse, false);

  NativeJumpTableSwitchIndexOptions options;
  options.Resolver = &resolver;
  NativeJumpTableSwitchIndexSummary summary =
      runNativeJumpTableSwitchIndex(module, options);
  ok &= expect(summary.SwitchesRewritten == 0,
               "false edge of ult guard does not prove upper bound");
  llvm::SwitchInst *switchInst = findSwitch(info.SwitchBlock);
  ok &= expect(switchInst != nullptr &&
                   switchInst->getCondition() == info.Load,
               "wrong-edge switch condition stays on table load");
  ok &= expect(info.Load->getParent() != nullptr,
               "wrong-edge table load preserved");
  ok &= verifyModule(module, "wrong-edge");
  return ok;
}

bool testFoldedGuardWraparoundMismatchNotRewritten() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("jumptable-folded-mismatch", context);
  module.setDataLayout("e-p:64:64");
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *ptrTy = llvm::PointerType::get(context, 0);
  NativeAddressResolver resolver;
  std::vector<uint8_t> bytes(0x100, 0);
  putU32(bytes, 0x5000, 0x5040, 100);
  putU32(bytes, 0x5000, 0x5044, 200);
  putU32(bytes, 0x5000, 0x5048, 100);
  putU32(bytes, 0x5000, 0x504c, 300);
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(0x5000, bytes);
  resolver.addImmutableDataRange(0x5000, bytes.size());

  auto *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i32}, false),
      llvm::GlobalValue::InternalLinkage, "folded_mismatch", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *sw =
      llvm::BasicBlock::Create(context, "sw", function);
  llvm::BasicBlock *out =
      llvm::BasicBlock::Create(context, "out", function);
  llvm::BasicBlock *a = llvm::BasicBlock::Create(context, "a", function);
  llvm::BasicBlock *b = llvm::BasicBlock::Create(context, "b", function);
  llvm::BasicBlock *c = llvm::BasicBlock::Create(context, "c", function);
  llvm::BasicBlock *trap =
      llvm::BasicBlock::Create(context, "trap", function);
  llvm::IRBuilder<> builder(context);
  builder.SetInsertPoint(entry);
  llvm::Value *shifted = builder.CreateAdd(
      function->getArg(0), llvm::ConstantInt::getSigned(i32, -120));
  llvm::Value *outside = builder.CreateICmpULT(
      shifted, llvm::ConstantInt::getSigned(i32, -4));
  builder.CreateCondBr(outside, out, sw);
  builder.SetInsertPoint(sw);
  // Guard false edge proves (ch - 116) < 4; this index is (ch - 115),
  // so C1 - C2 != -Base and the transformation must bail out.
  llvm::Value *index = builder.CreateAdd(
      function->getArg(0), llvm::ConstantInt::getSigned(i32, -115));
  llvm::Value *index64 = builder.CreateZExt(index, i64);
  llvm::Value *scaled = builder.CreateShl(
      index64, llvm::ConstantInt::get(i64, 2));
  llvm::Value *address = builder.CreateAdd(
      scaled, llvm::ConstantInt::get(i64, 0x5040));
  llvm::Value *pointer = builder.CreateIntToPtr(address, ptrTy);
  auto *load = builder.CreateLoad(i32, pointer);
  auto *switchInst = builder.CreateSwitch(load, trap, 3);
  switchInst->addCase(llvm::ConstantInt::get(i32, 100), a);
  switchInst->addCase(llvm::ConstantInt::get(i32, 200), b);
  switchInst->addCase(llvm::ConstantInt::get(i32, 300), c);
  for (llvm::BasicBlock *block : {out, a, b, c, trap}) {
    builder.SetInsertPoint(block);
    builder.CreateRetVoid();
  }

  NativeJumpTableSwitchIndexOptions options;
  options.Resolver = &resolver;
  NativeJumpTableSwitchIndexSummary summary =
      runNativeJumpTableSwitchIndex(module, options);
  ok &= expect(summary.SwitchesRewritten == 0,
               "wraparound offset mismatch is not rewritten");
  ok &= expect(switchInst->getCondition() == load,
               "mismatch switch condition stays on load");
  ok &= expect(load->getParent() != nullptr,
               "mismatch table load preserved");
  ok &= verifyModule(module, "folded-mismatch");
  return ok;
}

bool testRelocatedTableEntryNotRewritten() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("jumptable-relocated", context);
  module.setDataLayout("e-p:64:64");
  NativeAddressResolver resolver;
  const uint32_t entries[] = {100, 200, 100, 300};
  setupStandardResolver(resolver, entries);
  resolver.addRelocatedSlotRange(0x5040 + 2 * 4, 4);
  StandardInfo info =
      buildStandardFunction(context, module, StandardGuard::UltTrue, false);

  NativeJumpTableSwitchIndexOptions options;
  options.Resolver = &resolver;
  NativeJumpTableSwitchIndexSummary summary =
      runNativeJumpTableSwitchIndex(module, options);
  ok &= expect(summary.SwitchesRewritten == 0,
               "relocated table entry prevents rewrite");
  llvm::SwitchInst *switchInst = findSwitch(info.SwitchBlock);
  ok &= expect(switchInst != nullptr &&
                   switchInst->getCondition() == info.Load,
               "relocated-table switch condition stays on load");
  ok &= expect(info.Load->getParent() != nullptr,
               "relocated-table load preserved");
  ok &= verifyModule(module, "relocated");
  return ok;
}

bool testLoadWithLiveUserSwitchesButKeepsLoad() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("jumptable-live-load", context);
  module.setDataLayout("e-p:64:64");
  NativeAddressResolver resolver;
  const uint32_t entries[] = {100, 100, 100, 100};
  setupStandardResolver(resolver, entries);
  StandardInfo info =
      buildStandardFunction(context, module, StandardGuard::UltTrue, true);

  NativeJumpTableSwitchIndexOptions options;
  options.Resolver = &resolver;
  NativeJumpTableSwitchIndexSummary summary =
      runNativeJumpTableSwitchIndex(module, options);
  ok &= expect(summary.SwitchesRewritten == 1,
               "live-load switch is still rewritten");
  llvm::SwitchInst *switchInst = findSwitch(info.SwitchBlock);
  ok &= expect(switchInst != nullptr &&
                   switchInst->getCondition() == info.Index,
               "live-load switch condition becomes index");
  ok &= expect(switchInst != nullptr &&
                   switchInst->getDefaultDest() == info.A &&
                   switchInst->getNumCases() == 0,
               "live-load switch uses most frequent destination");
  ok &= expect(info.Load->getParent() != nullptr,
               "load with another live user is preserved");
  llvm::Function *sink = module.getFunction("sink");
  bool foundCall = false;
  for (llvm::Instruction &instruction : *info.SwitchBlock) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction)) {
      if (call->getCalledFunction() == sink) {
        foundCall |= call->getArgOperand(0) == info.Load;
      }
    }
  }
  ok &= expect(foundCall, "sink call still uses the original load value");
  ok &= verifyModule(module, "live-load");
  return ok;
}

bool testPhiPreservationOnDroppedAndKeptSuccessors() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("jumptable-phi", context);
  module.setDataLayout("e-p:64:64");
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *ptrTy = llvm::PointerType::get(context, 0);
  NativeAddressResolver resolver;
  std::vector<uint8_t> bytes(0x100, 0);
  putU32(bytes, 0x5000, 0x5040, 10);
  putU32(bytes, 0x5000, 0x5044, 10);
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(0x5000, bytes);
  resolver.addImmutableDataRange(0x5000, bytes.size());

  auto *sink = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i32}, false),
      llvm::GlobalValue::ExternalLinkage, "sink", module);
  auto *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i32, i32, i32}, false),
      llvm::GlobalValue::InternalLinkage, "phi_fn", module);
  llvm::Value *idx = function->getArg(0);
  llvm::Value *x = function->getArg(1);
  llvm::Value *y = function->getArg(2);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *sw =
      llvm::BasicBlock::Create(context, "sw", function);
  llvm::BasicBlock *out =
      llvm::BasicBlock::Create(context, "out", function);
  llvm::BasicBlock *a = llvm::BasicBlock::Create(context, "a", function);
  llvm::BasicBlock *d = llvm::BasicBlock::Create(context, "d", function);
  llvm::BasicBlock *e = llvm::BasicBlock::Create(context, "e", function);

  llvm::IRBuilder<> builder(context);
  builder.SetInsertPoint(entry);
  llvm::Value *inBounds = builder.CreateICmpULT(
      idx, llvm::ConstantInt::get(i32, 2));
  builder.CreateCondBr(inBounds, sw, out);
  builder.SetInsertPoint(out);
  builder.CreateBr(d);
  builder.SetInsertPoint(sw);
  llvm::Value *idx64 = builder.CreateZExt(idx, i64);
  llvm::Value *scaled = builder.CreateShl(
      idx64, llvm::ConstantInt::get(i64, 2));
  llvm::Value *address = builder.CreateAdd(
      scaled, llvm::ConstantInt::get(i64, 0x5040));
  llvm::Value *pointer = builder.CreateIntToPtr(address, ptrTy);
  auto *load = builder.CreateLoad(i32, pointer);
  auto *switchInst = builder.CreateSwitch(load, e, 2);
  switchInst->addCase(llvm::ConstantInt::get(i32, 10), a);
  switchInst->addCase(llvm::ConstantInt::get(i32, 20), d);

  builder.SetInsertPoint(a);
  auto *phiA = builder.CreatePHI(i32, 1, "pa");
  builder.CreateCall(sink, {phiA});
  builder.CreateRetVoid();
  phiA->addIncoming(x, sw);

  builder.SetInsertPoint(d);
  auto *phiD = builder.CreatePHI(i32, 2, "pd");
  builder.CreateCall(sink, {phiD});
  builder.CreateRetVoid();
  phiD->addIncoming(x, sw);
  phiD->addIncoming(y, out);

  builder.SetInsertPoint(e);
  auto *phiE = builder.CreatePHI(i32, 1, "pe");
  builder.CreateCall(sink, {phiE});
  builder.CreateRetVoid();
  phiE->addIncoming(x, sw);

  NativeJumpTableSwitchIndexOptions options;
  options.Resolver = &resolver;
  NativeJumpTableSwitchIndexSummary summary =
      runNativeJumpTableSwitchIndex(module, options);
  ok &= expect(summary.SwitchesRewritten == 1,
               "phi switch rewritten");
  ok &= verifyModule(module, "phi");
  llvm::SwitchInst *rewritten = findSwitch(sw);
  ok &= expect(rewritten != nullptr &&
                   rewritten->getCondition() == idx &&
                   rewritten->getDefaultDest() == a &&
                   rewritten->getNumCases() == 0,
               "phi switch uses index and A as default");
  auto *newPhiA = llvm::dyn_cast<llvm::PHINode>(&a->front());
  ok &= expect(newPhiA != nullptr &&
                   newPhiA->getNumIncomingValues() == 1 &&
                   newPhiA->getIncomingBlock(0) == sw &&
                   newPhiA->getIncomingValue(0) == x,
               "kept successor PHI retains its sw incoming value");
  auto *newPhiD = llvm::dyn_cast<llvm::PHINode>(&d->front());
  ok &= expect(newPhiD != nullptr &&
                   newPhiD->getNumIncomingValues() == 1 &&
                   newPhiD->getIncomingBlock(0) == out &&
                   newPhiD->getIncomingValue(0) == y,
               "dropped successor PHI removes sw incoming and keeps out");
  ok &= expect(e->phis().empty(),
               "empty PHI for unreachable dropped successor is deleted");
  ok &= expect(load->getParent() == nullptr &&
                   findLoad(function) == nullptr,
               "phi test dead load chain erased");
  return ok;
}

bool testPhiEdgeMultiplicityUpdates() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("jumptable-phi-multiplicity", context);
  module.setDataLayout("e-p:64:64");
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *ptrTy = llvm::PointerType::get(context, 0);
  NativeAddressResolver resolver;
  const uint32_t entries[] = {10, 10, 20, 20, 20};
  setupStandardResolver(resolver, entries);

  auto *sink = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i32}, false),
      llvm::GlobalValue::ExternalLinkage, "sink", module);
  auto *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i32, i32, i32}, false),
      llvm::GlobalValue::InternalLinkage, "phi_multiplicity_fn", module);
  llvm::Value *idx = function->getArg(0);
  llvm::Value *x = function->getArg(1);
  llvm::Value *y = function->getArg(2);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *sw =
      llvm::BasicBlock::Create(context, "sw", function);
  llvm::BasicBlock *out =
      llvm::BasicBlock::Create(context, "out", function);
  llvm::BasicBlock *d =
      llvm::BasicBlock::Create(context, "d", function);
  llvm::BasicBlock *a =
      llvm::BasicBlock::Create(context, "a", function);
  llvm::BasicBlock *b =
      llvm::BasicBlock::Create(context, "b", function);

  llvm::IRBuilder<> builder(context);
  builder.SetInsertPoint(entry);
  llvm::Value *inBounds = builder.CreateICmpULT(
      idx, llvm::ConstantInt::get(i32, 5));
  builder.CreateCondBr(inBounds, sw, out);
  builder.SetInsertPoint(out);
  builder.CreateBr(d);
  builder.SetInsertPoint(sw);
  llvm::Value *idx64 = builder.CreateZExt(idx, i64);
  llvm::Value *scaled = builder.CreateShl(
      idx64, llvm::ConstantInt::get(i64, 2));
  llvm::Value *address = builder.CreateAdd(
      scaled, llvm::ConstantInt::get(i64, 0x5040));
  llvm::Value *pointer = builder.CreateIntToPtr(address, ptrTy);
  auto *load = builder.CreateLoad(i32, pointer);
  auto *switchInst = builder.CreateSwitch(load, d, 3);
  switchInst->addCase(llvm::ConstantInt::get(i32, 10), a);
  switchInst->addCase(llvm::ConstantInt::get(i32, 20), b);
  switchInst->addCase(llvm::ConstantInt::get(i32, 40), d);

  builder.SetInsertPoint(a);
  auto *phiA = builder.CreatePHI(i32, 1, "pa");
  builder.CreateCall(sink, {phiA});
  builder.CreateRetVoid();
  phiA->addIncoming(x, sw);

  builder.SetInsertPoint(b);
  auto *phiB = builder.CreatePHI(i32, 1, "pb");
  builder.CreateCall(sink, {phiB});
  builder.CreateRetVoid();
  phiB->addIncoming(y, sw);

  builder.SetInsertPoint(d);
  auto *phiD = builder.CreatePHI(i32, 3, "pd");
  builder.CreateCall(sink, {phiD});
  builder.CreateRetVoid();
  phiD->addIncoming(x, sw);
  phiD->addIncoming(x, sw);
  phiD->addIncoming(y, out);

  NativeJumpTableSwitchIndexOptions options;
  options.Resolver = &resolver;
  NativeJumpTableSwitchIndexSummary summary =
      runNativeJumpTableSwitchIndex(module, options);
  ok &= expect(summary.SwitchesRewritten == 1,
               "phi multiplicity switch rewritten");
  ok &= expect(summary.TableEntriesRead == 5,
               "phi multiplicity read five table entries");
  ok &= expect(summary.CasesEmitted == 2,
               "phi multiplicity emits two A cases");
  ok &= verifyLlvmFunction(function, "phi-multiplicity");
  ok &= verifyModule(module, "phi-multiplicity");

  llvm::SwitchInst *rewritten = findSwitch(sw);
  ok &= expect(rewritten != nullptr &&
                   rewritten->getCondition() == idx &&
                   rewritten->getDefaultDest() == b &&
                   rewritten->getNumCases() == 2,
               "phi multiplicity switch uses idx with B default");
  if (rewritten != nullptr) {
    const unsigned edgeA = countSwitchEdges(rewritten, a);
    const unsigned edgeB = countSwitchEdges(rewritten, b);
    const unsigned edgeD = countSwitchEdges(rewritten, d);
    ok &= expect(edgeA == 2 && edgeB == 1 && edgeD == 0,
                 "phi multiplicity edge counts are A=2 B=1 D=0");
    auto *newPhiA = llvm::dyn_cast<llvm::PHINode>(&a->front());
    auto *newPhiB = llvm::dyn_cast<llvm::PHINode>(&b->front());
    auto *newPhiD = llvm::dyn_cast<llvm::PHINode>(&d->front());
    ok &= expect(newPhiA != nullptr &&
                     countPhiIncomingFrom(newPhiA, sw) == edgeA &&
                     newPhiA->getNumIncomingValues() == 2,
                 "A PHI has two sw incoming values for two edges");
    if (newPhiA != nullptr) {
      for (unsigned index = 0; index < newPhiA->getNumIncomingValues();
           ++index) {
        ok &= expect(newPhiA->getIncomingBlock(index) == sw &&
                         newPhiA->getIncomingValue(index) == x,
                     "A PHI duplicates the original sw incoming value");
      }
    }
    ok &= expect(newPhiB != nullptr &&
                     countPhiIncomingFrom(newPhiB, sw) == edgeB &&
                     newPhiB->getNumIncomingValues() == 1 &&
                     newPhiB->getIncomingValue(0) == y,
                 "B PHI keeps its single sw incoming value");
    ok &= expect(newPhiD != nullptr &&
                     countPhiIncomingFrom(newPhiD, sw) == edgeD &&
                     newPhiD->getNumIncomingValues() == 1 &&
                     newPhiD->getIncomingBlock(0) == out &&
                     newPhiD->getIncomingValue(0) == y,
                 "D PHI drops sw edges and keeps the out edge");
  }
  ok &= expect(load->getParent() == nullptr &&
                   findLoad(function) == nullptr,
               "phi multiplicity dead load chain erased");
  return ok;
}

bool testPhiDefaultAlsoCaseCollapse() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("jumptable-phi-collapse", context);
  module.setDataLayout("e-p:64:64");
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *ptrTy = llvm::PointerType::get(context, 0);
  NativeAddressResolver resolver;
  const uint32_t entries[] = {40, 40};
  setupStandardResolver(resolver, entries);

  auto *sink = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i32}, false),
      llvm::GlobalValue::ExternalLinkage, "sink", module);
  auto *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i32, i32}, false),
      llvm::GlobalValue::InternalLinkage, "phi_collapse_fn", module);
  llvm::Value *idx = function->getArg(0);
  llvm::Value *x = function->getArg(1);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *sw =
      llvm::BasicBlock::Create(context, "sw", function);
  llvm::BasicBlock *out =
      llvm::BasicBlock::Create(context, "out", function);
  llvm::BasicBlock *d =
      llvm::BasicBlock::Create(context, "d", function);

  llvm::IRBuilder<> builder(context);
  builder.SetInsertPoint(entry);
  llvm::Value *inBounds = builder.CreateICmpULT(
      idx, llvm::ConstantInt::get(i32, 2));
  builder.CreateCondBr(inBounds, sw, out);
  builder.SetInsertPoint(sw);
  llvm::Value *idx64 = builder.CreateZExt(idx, i64);
  llvm::Value *scaled = builder.CreateShl(
      idx64, llvm::ConstantInt::get(i64, 2));
  llvm::Value *address = builder.CreateAdd(
      scaled, llvm::ConstantInt::get(i64, 0x5040));
  llvm::Value *pointer = builder.CreateIntToPtr(address, ptrTy);
  auto *load = builder.CreateLoad(i32, pointer);
  auto *switchInst = builder.CreateSwitch(load, d, 1);
  switchInst->addCase(llvm::ConstantInt::get(i32, 40), d);

  builder.SetInsertPoint(d);
  auto *phiD = builder.CreatePHI(i32, 2, "pd");
  builder.CreateCall(sink, {phiD});
  builder.CreateRetVoid();
  phiD->addIncoming(x, sw);
  phiD->addIncoming(x, sw);
  builder.SetInsertPoint(out);
  builder.CreateRetVoid();

  NativeJumpTableSwitchIndexOptions options;
  options.Resolver = &resolver;
  NativeJumpTableSwitchIndexSummary summary =
      runNativeJumpTableSwitchIndex(module, options);
  ok &= expect(summary.SwitchesRewritten == 1,
               "phi collapse switch rewritten");
  ok &= expect(summary.CasesEmitted == 0,
               "phi collapse emits no cases");
  ok &= verifyLlvmFunction(function, "phi-collapse");
  ok &= verifyModule(module, "phi-collapse");
  llvm::SwitchInst *rewritten = findSwitch(sw);
  ok &= expect(rewritten != nullptr &&
                   rewritten->getCondition() == idx &&
                   rewritten->getDefaultDest() == d &&
                   rewritten->getNumCases() == 0,
               "phi collapse switch uses idx with D default");
  if (rewritten != nullptr) {
    const unsigned edgeD = countSwitchEdges(rewritten, d);
    auto *newPhiD = llvm::dyn_cast<llvm::PHINode>(&d->front());
    ok &= expect(edgeD == 1 && newPhiD != nullptr &&
                     countPhiIncomingFrom(newPhiD, sw) == edgeD &&
                     newPhiD->getNumIncomingValues() == 1 &&
                     newPhiD->getIncomingValue(0) == x,
                 "default-also-case PHI collapses from two edges to one");
  }
  ok &= expect(load->getParent() == nullptr &&
                   findLoad(function) == nullptr,
               "phi collapse dead load chain erased");
  return ok;
}

bool testUleUgtGuardsAndZeroBoundRejection() {
  bool ok = true;
  auto runScenario = [&](llvm::ICmpInst::Predicate predicate, uint32_t bound,
                         bool switchOnTrue, bool expectRewrite,
                         const std::string &label) -> bool {
    bool scenarioOk = true;
    llvm::LLVMContext context;
    llvm::Module module("guard-" + label, context);
    module.setDataLayout("e-p:64:64");
    auto *i32 = llvm::Type::getInt32Ty(context);
    auto *i64 = llvm::Type::getInt64Ty(context);
    auto *voidTy = llvm::Type::getVoidTy(context);
    auto *ptrTy = llvm::PointerType::get(context, 0);
    NativeAddressResolver resolver;
    const uint32_t entries[] = {100, 200, 100, 300};
    setupStandardResolver(resolver, entries);

    auto *function = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {i32}, false),
        llvm::GlobalValue::InternalLinkage, "guard_fn", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::BasicBlock *sw =
        llvm::BasicBlock::Create(context, "sw", function);
    llvm::BasicBlock *out =
        llvm::BasicBlock::Create(context, "out", function);
    llvm::BasicBlock *a =
        llvm::BasicBlock::Create(context, "a", function);
    llvm::BasicBlock *b =
        llvm::BasicBlock::Create(context, "b", function);
    llvm::BasicBlock *c =
        llvm::BasicBlock::Create(context, "c", function);
    llvm::BasicBlock *trap =
        llvm::BasicBlock::Create(context, "trap", function);

    llvm::IRBuilder<> builder(context);
    builder.SetInsertPoint(entry);
    llvm::Value *index = function->getArg(0);
    llvm::Value *condition = builder.CreateICmp(
        predicate, index, llvm::ConstantInt::get(i32, bound));
    if (switchOnTrue) {
      builder.CreateCondBr(condition, sw, out);
    } else {
      builder.CreateCondBr(condition, out, sw);
    }
    builder.SetInsertPoint(sw);
    llvm::Value *index64 = builder.CreateZExt(index, i64);
    llvm::Value *scaled = builder.CreateShl(
        index64, llvm::ConstantInt::get(i64, 2));
    llvm::Value *address = builder.CreateAdd(
        scaled, llvm::ConstantInt::get(i64, 0x5040));
    llvm::Value *pointer = builder.CreateIntToPtr(address, ptrTy);
    auto *load = builder.CreateLoad(i32, pointer);
    auto *switchInst = builder.CreateSwitch(load, trap, 3);
    switchInst->addCase(llvm::ConstantInt::get(i32, 100), a);
    switchInst->addCase(llvm::ConstantInt::get(i32, 200), b);
    switchInst->addCase(llvm::ConstantInt::get(i32, 300), c);
    for (llvm::BasicBlock *block : {out, a, b, c, trap}) {
      builder.SetInsertPoint(block);
      builder.CreateRetVoid();
    }

    NativeJumpTableSwitchIndexOptions options;
    options.Resolver = &resolver;
    NativeJumpTableSwitchIndexSummary summary =
        runNativeJumpTableSwitchIndex(module, options);
    scenarioOk &= verifyLlvmFunction(function, label);
    scenarioOk &= verifyModule(module, label);
    llvm::SwitchInst *rewritten = findSwitch(sw);
    if (expectRewrite) {
      scenarioOk &= expect(summary.SwitchesRewritten == 1 &&
                               summary.TableEntriesRead == 4 &&
                               summary.CasesEmitted == 2,
                           label + " rewrites with four entries");
      scenarioOk &= expect(rewritten != nullptr &&
                               rewritten->getCondition() == index &&
                               rewritten->getDefaultDest() == a &&
                               rewritten->getNumCases() == 2,
                           label + " uses index, A default, two cases");
      if (rewritten != nullptr) {
        bool sawB = false;
        bool sawC = false;
        for (auto &caseHandle : rewritten->cases()) {
          const uint64_t value = caseHandle.getCaseValue()->getZExtValue();
          if (value == 1) {
            sawB |= caseHandle.getCaseSuccessor() == b;
          } else if (value == 3) {
            sawC |= caseHandle.getCaseSuccessor() == c;
          } else {
            scenarioOk &= expect(false, label + " has unexpected case value");
          }
        }
        scenarioOk &= expect(sawB && sawC, label + " has cases 1 -> B, 3 -> C");
      }
      scenarioOk &= expect(load->getParent() == nullptr &&
                               findLoad(function) == nullptr,
                           label + " erases dead table load");
    } else {
      scenarioOk &= expect(summary.SwitchesRewritten == 0,
                           label + " is not rewritten");
      scenarioOk &= expect(rewritten != nullptr &&
                               rewritten->getCondition() == load,
                           label + " keeps switch condition on load");
      scenarioOk &= expect(load->getParent() != nullptr,
                           label + " preserves dead table load");
    }
    return scenarioOk;
  };

  ok &= expect(runScenario(llvm::ICmpInst::ICMP_ULE, 3, true, true,
                           "ule-true"),
               "ule true-edge guard proves bound");
  ok &= expect(runScenario(llvm::ICmpInst::ICMP_UGT, 3, false, true,
                           "ugt-false"),
               "ugt false-edge guard proves bound");
  ok &= expect(runScenario(llvm::ICmpInst::ICMP_ULT, 0, true, false,
                           "ult-zero"),
               "ult zero bound is rejected");
  ok &= expect(runScenario(llvm::ICmpInst::ICMP_ULE, 0xffffffffu, true, false,
                           "ule-all-ones"),
               "ule all-ones bound is rejected");
  ok &= expect(runScenario(llvm::ICmpInst::ICMP_UGE, 0, true, false,
                           "uge-zero"),
               "uge zero lower bound is rejected");
  return ok;
}

bool testI64TableAndMulStride() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("jumptable-i64", context);
  module.setDataLayout("e-p:64:64");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *ptrTy = llvm::PointerType::get(context, 0);
  NativeAddressResolver resolver;
  std::vector<uint8_t> bytes(0x100, 0);
  putU64(bytes, 0x5000, 0x5040, 0x1111);
  putU64(bytes, 0x5000, 0x5048, 0x2222);
  putU64(bytes, 0x5000, 0x5050, 0x1111);
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(0x5000, bytes);
  resolver.addImmutableDataRange(0x5000, bytes.size());

  auto *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::InternalLinkage, "i64_fn", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *sw =
      llvm::BasicBlock::Create(context, "sw", function);
  llvm::BasicBlock *out =
      llvm::BasicBlock::Create(context, "out", function);
  llvm::BasicBlock *a = llvm::BasicBlock::Create(context, "a", function);
  llvm::BasicBlock *b = llvm::BasicBlock::Create(context, "b", function);
  llvm::BasicBlock *trap =
      llvm::BasicBlock::Create(context, "trap", function);
  llvm::IRBuilder<> builder(context);
  builder.SetInsertPoint(entry);
  llvm::Value *tooLarge = builder.CreateICmpUGE(
      function->getArg(0), llvm::ConstantInt::get(i64, 3));
  builder.CreateCondBr(tooLarge, out, sw);
  builder.SetInsertPoint(sw);
  llvm::Value *scaled = builder.CreateMul(
      function->getArg(0), llvm::ConstantInt::get(i64, 8));
  llvm::Value *address = builder.CreateAdd(
      llvm::ConstantInt::get(i64, 0x5040), scaled);
  llvm::Value *pointer = builder.CreateIntToPtr(address, ptrTy);
  auto *load = builder.CreateLoad(i64, pointer);
  auto *switchInst = builder.CreateSwitch(load, trap, 2);
  switchInst->addCase(llvm::ConstantInt::get(i64, 0x1111), a);
  switchInst->addCase(llvm::ConstantInt::get(i64, 0x2222), b);
  for (llvm::BasicBlock *block : {out, a, b, trap}) {
    builder.SetInsertPoint(block);
    builder.CreateRetVoid();
  }

  NativeJumpTableSwitchIndexOptions options;
  options.Resolver = &resolver;
  NativeJumpTableSwitchIndexSummary summary =
      runNativeJumpTableSwitchIndex(module, options);
  ok &= expect(summary.SwitchesRewritten == 1,
               "i64 table switch rewritten once");
  ok &= expect(summary.CasesEmitted == 1,
               "i64 table emits only non-default case");
  llvm::SwitchInst *rewritten = findSwitch(sw);
  ok &= expect(rewritten != nullptr &&
                   rewritten->getCondition() == function->getArg(0) &&
                   rewritten->getDefaultDest() == a &&
                   rewritten->getNumCases() == 1,
               "i64 switch uses direct index and default A");
  if (rewritten != nullptr && rewritten->getNumCases() == 1) {
    auto caseHandle = *rewritten->case_begin();
    ok &= expect(caseHandle.getCaseValue()->getZExtValue() == 1 &&
                     caseHandle.getCaseSuccessor() == b,
                 "i64 case value 1 maps to B");
  }
  ok &= expect(load->getParent() == nullptr &&
                   findLoad(function) == nullptr,
               "i64 dead table chain erased");
  ok &= verifyModule(module, "i64-table");
  return ok;
}

bool testPipelineAndConfigIntegration() {
  bool ok = true;
  std::string error;
  auto config = parseNativeConfig(
      R"({"schema_version": 1, "pipeline": [
           {"stage": "jumptable-switch-index", "options": {"enable": true}},
           {"stage": "rodata-materialize"}]})",
      "/tmp/jumptable-config.json", NativePipelineInput::Binary, error);
  if (!expect(config.has_value(), "config parses: " + error)) {
    return false;
  }
  ok &= expect(config->Pipeline.size() == 2 &&
                   config->Pipeline[0].Kind ==
                       NativeStageKind::JumpTableSwitchIndex &&
                   config->Pipeline[0].JumpTableSwitchIndex.Enable,
               "jumptable-switch-index stage options parse");
  llvm::SmallString<128> printed;
  llvm::raw_svector_ostream printedStream(printed);
  printNativeStageOptions(config->Pipeline[0], printedStream);
  ok &= expect(printed.str().find("\"enable\"") != llvm::StringRef::npos &&
                   printed.str().find("true") != llvm::StringRef::npos,
               "jumptable-switch-index options print enable");

  NativeConfig defaults = defaultNativeConfig(NativePipelineInput::Binary);
  int jumpTableIndex = -1;
  int rodataIndex = -1;
  for (size_t index = 0; index < defaults.Pipeline.size(); ++index) {
    if (defaults.Pipeline[index].Kind ==
        NativeStageKind::JumpTableSwitchIndex) {
      jumpTableIndex = static_cast<int>(index);
    }
    if (defaults.Pipeline[index].Kind ==
        NativeStageKind::RodataMaterialize) {
      rodataIndex = static_cast<int>(index);
    }
  }
  ok &= expect(jumpTableIndex >= 0 && rodataIndex >= 0 &&
                   jumpTableIndex < rodataIndex,
               "default pipeline runs jumptable-switch-index before "
               "rodata-materialize");

  llvm::LLVMContext context;
  llvm::Module module("jumptable-pipeline", context);
  module.setDataLayout("e-p:64:64");
  NativeAddressResolver resolver;
  const uint32_t entries[] = {100, 200, 100, 300};
  setupStandardResolver(resolver, entries);
  StandardInfo info =
      buildStandardFunction(context, module, StandardGuard::UltTrue, false);

  // Run only the new stage through the pipeline driver.
  auto singleStage = parseNativeConfig(
      R"({"schema_version": 1, "pipeline": [
           {"stage": "jumptable-switch-index"}]})",
      "/tmp/jumptable-single.json", NativePipelineInput::Binary, error);
  if (!expect(singleStage.has_value(),
              "single-stage config parses: " + error)) {
    return false;
  }
  NativePipelineContext pipelineContext{module, *singleStage};
  pipelineContext.AddressResolver = &resolver;
  ok &= expect(runNativePipeline(pipelineContext, error),
               "pipeline runs jumptable-switch-index: " + error);
  llvm::SwitchInst *rewritten = findSwitch(info.SwitchBlock);
  ok &= expect(rewritten != nullptr &&
                   rewritten->getCondition() == info.Index,
               "pipeline stage rewrites switch to index");
  ok &= verifyModule(module, "pipeline-jumptable");
  return ok;
}

} // namespace

int main() {
  bool ok = true;
  ok &= testStandardBoundAndDeadCleanup();
  ok &= testFortuneFoldedGuard();
  ok &= testNoDominatingGuardNotRewritten();
  ok &= testWrongGuardEdgeNotRewritten();
  ok &= testFoldedGuardWraparoundMismatchNotRewritten();
  ok &= testRelocatedTableEntryNotRewritten();
  ok &= testLoadWithLiveUserSwitchesButKeepsLoad();
  ok &= testPhiPreservationOnDroppedAndKeptSuccessors();
  ok &= testPhiEdgeMultiplicityUpdates();
  ok &= testPhiDefaultAlsoCaseCollapse();
  ok &= testUleUgtGuardsAndZeroBoundRejection();
  ok &= testI64TableAndMulStride();
  ok &= testPipelineAndConfigIntegration();
  if (!ok) {
    return 1;
  }
  llvm::outs() << "native jumptable switch tests passed\n";
  return 0;
}
