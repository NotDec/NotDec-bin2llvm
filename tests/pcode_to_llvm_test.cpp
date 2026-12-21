#include "notdec-bin2llvm/passes/function-pointer/NativeFunctionPointerPromotion.h"
#include "notdec-bin2llvm/elf/NativeRelocationMetadata.h"
#include "notdec-bin2llvm/core/PcodeToLLVM.h"

#include "llvm/ADT/APInt.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

bool expect(bool condition, const std::string &message) {
  if (condition) {
    return true;
  }
  std::cerr << message << '\n';
  return false;
}

notdec::bin2llvm::VarnodeView constVarnode(uint64_t value, uint32_t size) {
  notdec::bin2llvm::VarnodeView varnode;
  varnode.Space = "const";
  varnode.Offset = value;
  varnode.Size = size;
  return varnode;
}

notdec::bin2llvm::VarnodeView uniqueVarnode(uint64_t offset, uint32_t size) {
  notdec::bin2llvm::VarnodeView varnode;
  varnode.Space = "unique";
  varnode.Offset = offset;
  varnode.Size = size;
  return varnode;
}

notdec::bin2llvm::VarnodeView ramVarnode(uint64_t offset, uint32_t size) {
  notdec::bin2llvm::VarnodeView varnode;
  varnode.Space = "ram";
  varnode.Offset = offset;
  varnode.Size = size;
  return varnode;
}

notdec::bin2llvm::VarnodeView registerVarnode(uint64_t offset, uint32_t size,
                                              std::string name) {
  notdec::bin2llvm::VarnodeView varnode;
  varnode.Space = "register";
  varnode.Offset = offset;
  varnode.Size = size;
  varnode.IsRegister = true;
  varnode.RegisterName = std::move(name);
  return varnode;
}

void addX64Registers(notdec::bin2llvm::PcodeProgram &program) {
  program.Registers.push_back({"register", 0x20, 8, "RSP"});
  program.Registers.push_back({"register", 0x288, 8, "RIP"});
}

notdec::bin2llvm::PcodeOpView rspSub8Op(uint64_t address,
                                         uint64_t instructionSize) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.InstructionSize = instructionSize;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::IntSub;
  op.OpcodeName = "INT_SUB";
  op.Output = registerVarnode(0x20, 8, "RSP");
  op.Inputs.push_back(registerVarnode(0x20, 8, "RSP"));
  op.Inputs.push_back(constVarnode(8, 8));
  return op;
}

notdec::bin2llvm::PcodeOpView rspAdd8Op(uint64_t address,
                                         uint64_t instructionSize) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.InstructionSize = instructionSize;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::IntAdd;
  op.OpcodeName = "INT_ADD";
  op.Output = registerVarnode(0x20, 8, "RSP");
  op.Inputs.push_back(registerVarnode(0x20, 8, "RSP"));
  op.Inputs.push_back(constVarnode(8, 8));
  return op;
}

notdec::bin2llvm::PcodeOpView storeReturnAddressOp(uint64_t address,
                                                   uint64_t instructionSize) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.InstructionSize = instructionSize;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Store;
  op.OpcodeName = "STORE";
  op.Inputs.push_back(constVarnode(0, 8));
  op.Inputs.push_back(registerVarnode(0x20, 8, "RSP"));
  op.Inputs.push_back(constVarnode(address + instructionSize, 8));
  return op;
}

notdec::bin2llvm::PcodeOpView callOp(uint64_t address, uint64_t target,
                                     uint64_t instructionSize) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.InstructionSize = instructionSize;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Call;
  op.OpcodeName = "CALL";
  op.Inputs.push_back(ramVarnode(target, 8));
  return op;
}

notdec::bin2llvm::PcodeOpView loadReturnTargetOp(uint64_t address,
                                                 uint64_t instructionSize) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.InstructionSize = instructionSize;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Load;
  op.OpcodeName = "LOAD";
  op.Output = registerVarnode(0x288, 8, "RIP");
  op.Inputs.push_back(constVarnode(0, 8));
  op.Inputs.push_back(registerVarnode(0x20, 8, "RSP"));
  return op;
}

notdec::bin2llvm::PcodeOpView x64ReturnOp(uint64_t address,
                                           uint64_t instructionSize) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.InstructionSize = instructionSize;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Return;
  op.OpcodeName = "RETURN";
  op.Inputs.push_back(registerVarnode(0x288, 8, "RIP"));
  return op;
}

notdec::bin2llvm::PcodeOpView copyOp(uint64_t address) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  op.OpcodeName = "COPY";
  op.Output = uniqueVarnode(0x100, 8);
  op.Inputs.push_back(constVarnode(0, 8));
  return op;
}

notdec::bin2llvm::PcodeOpView copyFromUnknownUniqueOp(uint64_t address) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  op.OpcodeName = "COPY";
  op.Output = uniqueVarnode(0x300, 8);
  op.Inputs.push_back(uniqueVarnode(0x200, 8));
  return op;
}

notdec::bin2llvm::PcodeOpView copyUniqueToUniqueOp(uint64_t address,
                                                   uint64_t outputOffset,
                                                   uint64_t inputOffset) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  op.OpcodeName = "COPY";
  op.Output = uniqueVarnode(outputOffset, 8);
  op.Inputs.push_back(uniqueVarnode(inputOffset, 8));
  return op;
}

notdec::bin2llvm::PcodeOpView copyToPartialRegisterOp(uint64_t address) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  op.OpcodeName = "COPY";
  op.Output = registerVarnode(0x0, 4, "EAX");
  op.Inputs.push_back(constVarnode(0x12345678, 4));
  return op;
}

notdec::bin2llvm::PcodeOpView copyFromPartialRegisterOp(uint64_t address) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  op.OpcodeName = "COPY";
  op.Output = uniqueVarnode(0x500, 4);
  op.Inputs.push_back(registerVarnode(0x0, 4, "EAX"));
  return op;
}

notdec::bin2llvm::PcodeOpView returnOp(uint64_t address) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Return;
  op.OpcodeName = "RETURN";
  op.Inputs.push_back(constVarnode(0, 8));
  return op;
}

notdec::bin2llvm::PcodeOpView branchOp(uint64_t address, uint64_t target) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Branch;
  op.OpcodeName = "BRANCH";
  op.Inputs.push_back(ramVarnode(target, 8));
  return op;
}

notdec::bin2llvm::PcodeOpView relativeBranchOp(uint64_t address,
                                               int8_t offset) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Branch;
  op.OpcodeName = "BRANCH";
  op.Inputs.push_back(constVarnode(static_cast<uint8_t>(offset), 1));
  return op;
}

notdec::bin2llvm::PcodeOpView cbranchOp(uint64_t address, uint64_t target) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::CBranch;
  op.OpcodeName = "CBRANCH";
  notdec::bin2llvm::VarnodeView targetVarnode;
  targetVarnode.Space = "ram";
  targetVarnode.Offset = target;
  targetVarnode.Size = 8;
  op.Inputs.push_back(std::move(targetVarnode));
  op.Inputs.push_back(constVarnode(1, 1));
  return op;
}

notdec::bin2llvm::PcodeOpView relativeCbranchOp(uint64_t address,
                                                int8_t offset) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::CBranch;
  op.OpcodeName = "CBRANCH";
  op.Inputs.push_back(constVarnode(static_cast<uint8_t>(offset), 1));
  op.Inputs.push_back(constVarnode(1, 1));
  return op;
}

notdec::bin2llvm::PcodeOpView branchIndOp(uint64_t address) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::BranchInd;
  op.OpcodeName = "BRANCHIND";
  op.Inputs.push_back(uniqueVarnode(0x200, 8));
  return op;
}

// 寄存器读只被常量掩码使用时，按掩码需要的字节读（BT 的位号 rcx & 63 只要一个字节）。
bool testMaskedRegisterReadNarrowsToNeededBytes() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);

  notdec::bin2llvm::PcodeOpView mask;
  mask.Address = 0x1000;
  mask.InstructionSize = 3;
  mask.Opcode = notdec::bin2llvm::PcodeOpcode::IntAnd;
  mask.OpcodeName = "INT_AND";
  mask.Output = uniqueVarnode(0x300, 8);
  mask.Inputs.push_back(registerVarnode(0x20, 8, "RSP"));
  mask.Inputs.push_back(constVarnode(0x3f, 8));
  program.Ops.push_back(mask);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "masked_register_read";
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "lowered function is missing")) {
    return false;
  }

  bool narrowRead = false;
  bool wholeRegisterRead = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && callee->getName() == "notdec.partial_read.i64.i8") {
        narrowRead = true;
      }
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (auto *global =
              llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand())) {
        if (global->getName() == "RSP") {
          wholeRegisterRead = true;
        }
      }
    }
  }
  if (!narrowRead || wholeRegisterRead) {
    module->print(llvm::errs(), nullptr);
  }
  return expect(narrowRead, "masked register read was not narrowed to one byte") &&
         expect(!wholeRegisterRead,
                "whole register load remained for a masked read");
}

// 掩码用和宽用是两个独立的读：掩码那次读收窄，宽用那次保持整寄存器读。
bool testMaskedRegisterReadKeepsWideUseOnItsOwnRead() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);

  notdec::bin2llvm::PcodeOpView mask;
  mask.Address = 0x1000;
  mask.InstructionSize = 3;
  mask.Opcode = notdec::bin2llvm::PcodeOpcode::IntAnd;
  mask.OpcodeName = "INT_AND";
  mask.Output = uniqueVarnode(0x300, 8);
  mask.Inputs.push_back(registerVarnode(0x20, 8, "RSP"));
  mask.Inputs.push_back(constVarnode(0x3f, 8));
  program.Ops.push_back(mask);

  notdec::bin2llvm::PcodeOpView add;
  add.Address = 0x1003;
  add.InstructionSize = 3;
  add.Opcode = notdec::bin2llvm::PcodeOpcode::IntAdd;
  add.OpcodeName = "INT_ADD";
  add.Output = uniqueVarnode(0x308, 8);
  add.Inputs.push_back(registerVarnode(0x20, 8, "RSP"));
  add.Inputs.push_back(constVarnode(0x10, 8));
  program.Ops.push_back(add);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "masked_and_wide_register_read";
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "lowered function is missing")) {
    return false;
  }

  bool narrowRead = false;
  llvm::LoadInst *wholeRegisterRead = nullptr;
  llvm::BinaryOperator *wideAdd = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && callee->getName() == "notdec.partial_read.i64.i8") {
        narrowRead = true;
      }
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (auto *global =
              llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand())) {
        if (global->getName() == "RSP") {
          wholeRegisterRead = load;
        }
      }
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (binary->getOpcode() == llvm::Instruction::Add) {
        wideAdd = binary;
      }
    }
  }
  if (!narrowRead || wholeRegisterRead == nullptr || wideAdd == nullptr ||
      wideAdd->getOperand(0) != wholeRegisterRead) {
    module->print(llvm::errs(), nullptr);
  }
  return expect(narrowRead, "masked use was not narrowed") &&
         expect(wholeRegisterRead != nullptr,
                "wide use lost its whole register read") &&
         expect(wideAdd != nullptr &&
                    wideAdd->getOperand(0) == wholeRegisterRead,
                "wide use no longer reads the whole register");
}

// 没有掩码用途的整寄存器读保持原样。
bool testWideOnlyRegisterReadStaysWholeRegister() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);

  notdec::bin2llvm::PcodeOpView add;
  add.Address = 0x1000;
  add.InstructionSize = 3;
  add.Opcode = notdec::bin2llvm::PcodeOpcode::IntAdd;
  add.OpcodeName = "INT_ADD";
  add.Output = uniqueVarnode(0x300, 8);
  add.Inputs.push_back(registerVarnode(0x20, 8, "RSP"));
  add.Inputs.push_back(constVarnode(0x10, 8));
  program.Ops.push_back(add);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "wide_only_register_read";
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "lowered function is missing")) {
    return false;
  }

  bool narrowRead = false;
  bool wholeRegisterRead = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && callee->getName() == "notdec.partial_read.i64.i8") {
        narrowRead = true;
      }
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (auto *global =
              llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand())) {
        if (global->getName() == "RSP") {
          wholeRegisterRead = true;
        }
      }
    }
  }
  return expect(!narrowRead, "register read was narrowed without a mask use") &&
         expect(wholeRegisterRead, "whole register read disappeared");
}

// sleigh 对静态地址的内存写不是 CPUI_STORE，而是 "ram 空间 varnode = 值" 的
// COPY/算术赋值。这里断言这种赋值会落成真实 store，而不是只进 SSA 缓存。
bool testStaticMemoryWriteIsLiftedAsStore() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);

  notdec::bin2llvm::PcodeOpView op;
  op.Address = 0x1000;
  op.InstructionSize = 7;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  op.OpcodeName = "COPY";
  op.Output = ramVarnode(0x143a0, 8);
  op.Inputs.push_back(constVarnode(0x1234, 8));
  program.Ops.push_back(op);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "static_memory_write";
  // native 主链用 IntToPtr 内存模型：静态地址一律是 inttoptr 常量表达式。
  config.MemoryModel = notdec::bin2llvm::PcodeMemoryModel::IntToPtr;

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "lowered function is missing")) {
    return false;
  }

  bool stored = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    auto *target =
        llvm::dyn_cast<llvm::ConstantExpr>(store->getPointerOperand());
    if (target == nullptr ||
        target->getOpcode() != llvm::Instruction::IntToPtr) {
      continue;
    }
    auto *address = llvm::dyn_cast<llvm::ConstantInt>(target->getOperand(0));
    if (address != nullptr && address->getZExtValue() == 0x143a0) {
      stored = true;
    }
  }

  if (!stored) {
    module->print(llvm::errs(), nullptr);
  }
  return expect(stored, "static address write was not lifted as a store") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after static memory write test");
}

// 没建模的 Sleigh userop（CALLOTHER）不能退化成笼统的
// notdec_pcode_CALLOTHER_i64：函数名要带 userop 名字和返回/参数类型，实参要
// 原样保留。前缀 notdec.register. 让 summary 把它当内置 intrinsic，不做 ABI
// 签名重写（旧路径就是在这里丢的实参）。
bool testUnknownUserOpGetsNamedPlaceholder() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.UserOpNames.resize(216);
  program.UserOpNames[215] = "crc32";

  notdec::bin2llvm::PcodeOpView op;
  op.Address = 0x1000;
  op.InstructionSize = 5;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::CallOther;
  op.OpcodeName = "CALLOTHER";
  op.Output = uniqueVarnode(0, 8);
  op.Inputs.push_back(constVarnode(215, 4));
  op.Inputs.push_back(constVarnode(0x1234, 8));
  op.Inputs.push_back(constVarnode(0x56, 1));
  program.Ops.push_back(op);
  program.Ops.push_back(returnOp(0x1005));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "named_userop";
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }

  llvm::Function *placeholder =
      module->getFunction("notdec.register.userop.crc32.i64.i64.i8");
  unsigned callArgs = 0;
  if (placeholder != nullptr) {
    for (llvm::User *user : placeholder->users()) {
      if (auto *call = llvm::dyn_cast<llvm::CallInst>(user)) {
        callArgs = call->arg_size();
      }
    }
  }
  return expect(placeholder != nullptr,
                "named userop placeholder was not created") &&
         expect(callArgs == 2,
                "userop placeholder call lost its arguments") &&
         expect(module->getFunction("notdec_pcode_CALLOTHER_i64") == nullptr,
                "named userop must not fall back to the generic CALLOTHER") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after named userop test");
}

// ud2/ud1 在 Sleigh 里是 CALLOTHER("invalidInstructionException") + BRANCHIND：
// BRANCHIND 把 userop 的返回值当作跳转目标。真实语义必然是 trap，不能 lower
// 成“先调用占位函数、再间接 tail call 它的返回值”。
bool testInvalidInstructionUserOpLowersToTrap() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.UserOpNames.resize(216);
  program.UserOpNames[77] = "invalidInstructionException";

  notdec::bin2llvm::PcodeOpView callOther;
  callOther.Address = 0x1000;
  callOther.InstructionSize = 2;
  callOther.Opcode = notdec::bin2llvm::PcodeOpcode::CallOther;
  callOther.OpcodeName = "CALLOTHER";
  callOther.Output = uniqueVarnode(0x6c580, 8);
  callOther.Inputs.push_back(constVarnode(77, 4));
  program.Ops.push_back(callOther);

  notdec::bin2llvm::PcodeOpView branchInd;
  branchInd.Address = 0x1000;
  branchInd.InstructionSize = 2;
  branchInd.Opcode = notdec::bin2llvm::PcodeOpcode::BranchInd;
  branchInd.OpcodeName = "BRANCHIND";
  branchInd.Inputs.push_back(uniqueVarnode(0x6c580, 8));
  program.Ops.push_back(branchInd);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "invalid_instruction_trap";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1002);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{});
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr,
              "invalid instruction trap function is missing")) {
    return false;
  }

  bool hasTrapCall = false;
  bool hasUnreachable = false;
  bool hasIndirectCall = false;
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &inst : block) {
      hasUnreachable |= llvm::isa<llvm::UnreachableInst>(&inst);
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      hasIndirectCall |= callee == nullptr;
      hasTrapCall |= callee != nullptr && callee->getName() == "llvm.trap";
    }
  }
  return expect(hasTrapCall,
                "invalid instruction did not lower to llvm.trap") &&
         expect(hasUnreachable,
                "invalid instruction did not terminate with unreachable") &&
         expect(!hasIndirectCall,
                "invalid instruction still lowered as an indirect call") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after invalid instruction lowering");
}

// 没有 userop 名字表时（手工构造的 program / 旧输入）退回编号命名，保证仍然是
// "一个 userop 一个占位函数"。
bool testUnknownUserOpWithoutNamesUsesIndex() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);

  notdec::bin2llvm::PcodeOpView op;
  op.Address = 0x2000;
  op.InstructionSize = 5;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::CallOther;
  op.OpcodeName = "CALLOTHER";
  op.Output = uniqueVarnode(0, 8);
  op.Inputs.push_back(constVarnode(215, 4));
  op.Inputs.push_back(constVarnode(0x1234, 8));
  op.Inputs.push_back(constVarnode(0x56, 1));
  program.Ops.push_back(op);
  program.Ops.push_back(returnOp(0x2005));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "unnamed_userop";
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  return expect(module->getFunction(
                    "notdec.register.userop.unknown_215.i64.i64.i8") != nullptr,
                "unnamed userop did not fall back to the index-based name") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after unnamed userop test");
}

llvm::APInt packedExpectedBits(unsigned bitWidth, uint64_t low,
                               uint64_t high = 0) {
  llvm::APInt value(bitWidth, low);
  if (bitWidth > 64) {
    value |= llvm::APInt(bitWidth, high).shl(64);
  }
  return value;
}

void appendPackedConstant(notdec::bin2llvm::PcodeProgram &program,
                          const notdec::bin2llvm::VarnodeView &output,
                          uint32_t widthBytes, uint64_t low, uint64_t high) {
  auto appendCopy = [&](const notdec::bin2llvm::VarnodeView &dest,
                        uint64_t value) {
    notdec::bin2llvm::PcodeOpView copy;
    copy.Address = 0x1000;
    copy.InstructionSize = 4;
    copy.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
    copy.OpcodeName = "COPY";
    copy.Output = dest;
    copy.Inputs.push_back(constVarnode(value, 8));
    program.Ops.push_back(copy);
  };

  if (widthBytes == 8) {
    appendCopy(output, low);
    return;
  }
  // 128-bit constant: PIECE(high64, low64), matching little-endian lane order.
  const notdec::bin2llvm::VarnodeView highVarnode =
      uniqueVarnode(output.Offset + 0x10, 8);
  const notdec::bin2llvm::VarnodeView lowVarnode =
      uniqueVarnode(output.Offset + 0x18, 8);
  appendCopy(highVarnode, high);
  appendCopy(lowVarnode, low);

  notdec::bin2llvm::PcodeOpView piece;
  piece.Address = 0x1000;
  piece.InstructionSize = 4;
  piece.Opcode = notdec::bin2llvm::PcodeOpcode::Piece;
  piece.OpcodeName = "PIECE";
  piece.Output = output;
  piece.Inputs.push_back(highVarnode);
  piece.Inputs.push_back(lowVarnode);
  program.Ops.push_back(piece);
}

llvm::Constant *foldFunctionOutput(llvm::Function &function,
                                   llvm::Instruction *outputInstruction) {
  const llvm::DataLayout &layout = function.getParent()->getDataLayout();
  std::vector<llvm::Instruction *> candidates;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (!instruction.getType()->isVoidTy() && !instruction.isTerminator()) {
      candidates.push_back(&instruction);
    }
  }
  llvm::Constant *foldedOutput = nullptr;
  for (llvm::Instruction *instruction : candidates) {
    llvm::Constant *folded =
        llvm::ConstantFoldInstruction(instruction, layout);
    if (folded == nullptr) {
      continue;
    }
    if (instruction == outputInstruction) {
      foldedOutput = folded;
    }
    instruction->replaceAllUsesWith(folded);
    instruction->eraseFromParent();
  }
  return foldedOutput;
}

struct PackedSaturateCase {
  const char *functionName;
  uint64_t userOpIndex;
  const char *userOpName;
  uint32_t widthBytes;
  unsigned srcLaneBytes;
  uint64_t dstLow;
  uint64_t dstHigh;
  uint64_t srcLow;
  uint64_t srcHigh;
  uint64_t expectedLow;
  uint64_t expectedHigh;
};

bool runPackedSaturateCase(const PackedSaturateCase &testCase) {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.UserOpNames.resize(216);
  program.UserOpNames[testCase.userOpIndex] = testCase.userOpName;

  const notdec::bin2llvm::VarnodeView dst =
      uniqueVarnode(0x100, testCase.widthBytes);
  const notdec::bin2llvm::VarnodeView src =
      uniqueVarnode(0x140, testCase.widthBytes);
  const notdec::bin2llvm::VarnodeView out =
      uniqueVarnode(0x180, testCase.widthBytes);
  appendPackedConstant(program, dst, testCase.widthBytes, testCase.dstLow,
                       testCase.dstHigh);
  appendPackedConstant(program, src, testCase.widthBytes, testCase.srcLow,
                       testCase.srcHigh);

  notdec::bin2llvm::PcodeOpView callOther;
  callOther.Address = 0x2000;
  callOther.InstructionSize = 4;
  callOther.Opcode = notdec::bin2llvm::PcodeOpcode::CallOther;
  callOther.OpcodeName = "CALLOTHER";
  callOther.Output = out;
  callOther.Inputs.push_back(constVarnode(testCase.userOpIndex, 4));
  callOther.Inputs.push_back(dst);
  callOther.Inputs.push_back(src);
  program.Ops.push_back(callOther);
  program.Ops.push_back(returnOp(0x2004));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = testCase.functionName;
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "packss function is missing")) {
    return false;
  }
  const bool verified = !llvm::verifyModule(*module, &llvm::errs());

  const unsigned laneCount = testCase.widthBytes / testCase.srcLaneBytes;
  const unsigned srcLaneBits = testCase.srcLaneBytes * 8;
  const unsigned dstLaneBits = srcLaneBits / 2;
  auto *srcLaneType = llvm::IntegerType::get(context, srcLaneBits);
  auto *dstLaneType = llvm::IntegerType::get(context, dstLaneBits);
  auto *srcVectorType = llvm::FixedVectorType::get(srcLaneType, laneCount);
  auto *dstVectorType = llvm::FixedVectorType::get(dstLaneType, laneCount);
  auto *packedVectorType =
      llvm::FixedVectorType::get(dstLaneType, laneCount * 2);
  auto *resultType =
      llvm::IntegerType::get(context, testCase.widthBytes * 8);

  bool hasPackssPlaceholder = false;
  for (llvm::Function &candidate : *module) {
    hasPackssPlaceholder |=
        candidate.getName().contains("notdec.register.userop.packss");
  }

  auto hasSplatBound = [](llvm::Value *operand, int64_t expected) {
    auto *constant = llvm::dyn_cast<llvm::Constant>(operand);
    if (constant == nullptr) {
      return false;
    }
    llvm::Constant *element = constant->getSplatValue();
    auto *integer = llvm::dyn_cast_or_null<llvm::ConstantInt>(element);
    return integer != nullptr && integer->getSExtValue() == expected;
  };

  unsigned smaxCount = 0;
  unsigned sminCount = 0;
  unsigned truncCount = 0;
  unsigned shuffleCount = 0;
  unsigned resultBitCastCount = 0;
  bool boundsOk = true;
  bool shuffleMaskOk = false;
  llvm::Instruction *resultBitCast = nullptr;
  const int64_t minValue = -(int64_t(1) << (dstLaneBits - 1));
  const int64_t maxValue = (int64_t(1) << (dstLaneBits - 1)) - 1;

  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        llvm::Intrinsic::ID intrinsicId = call->getIntrinsicID();
        if ((intrinsicId == llvm::Intrinsic::smax ||
             intrinsicId == llvm::Intrinsic::smin) &&
            call->getType() == srcVectorType && call->arg_size() == 2 &&
            call->getArgOperand(0)->getType() == srcVectorType) {
          boundsOk &= hasSplatBound(
              call->getArgOperand(1),
              intrinsicId == llvm::Intrinsic::smax ? minValue : maxValue);
          if (intrinsicId == llvm::Intrinsic::smax) {
            ++smaxCount;
          } else {
            ++sminCount;
          }
        }
      }
      if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(&instruction)) {
        if (trunc->getOperand(0)->getType() == srcVectorType &&
            trunc->getType() == dstVectorType) {
          ++truncCount;
        }
      }
      if (auto *shuffle =
              llvm::dyn_cast<llvm::ShuffleVectorInst>(&instruction)) {
        if (shuffle->getType() == packedVectorType &&
            shuffle->getOperand(0)->getType() == dstVectorType &&
            shuffle->getOperand(1)->getType() == dstVectorType) {
          ++shuffleCount;
          llvm::ArrayRef<int> mask = shuffle->getShuffleMask();
          bool matches = mask.size() == laneCount * 2;
          if (matches) {
            for (unsigned lane = 0; lane < laneCount; ++lane) {
              matches &= mask[lane] == static_cast<int>(lane);
              matches &= mask[laneCount + lane] ==
                         static_cast<int>(laneCount + lane);
            }
          }
          shuffleMaskOk |= matches;
        }
      }
      if (auto *bitCast = llvm::dyn_cast<llvm::BitCastInst>(&instruction)) {
        if (bitCast->getOperand(0)->getType() == packedVectorType &&
            bitCast->getType() == resultType) {
          ++resultBitCastCount;
          resultBitCast = &instruction;
        }
      }
    }
  }

  llvm::Constant *folded =
      resultBitCast != nullptr
          ? foldFunctionOutput(*function, resultBitCast)
          : nullptr;
  bool foldedMatches = false;
  if (auto *foldedInt = llvm::dyn_cast_or_null<llvm::ConstantInt>(folded)) {
    llvm::APInt expected = packedExpectedBits(
        testCase.widthBytes * 8, testCase.expectedLow, testCase.expectedHigh);
    foldedMatches = foldedInt->getValue() == expected;
  }

  return expect(verified, "module failed verifier after packss lowering") &&
         expect(!hasPackssPlaceholder,
                "packss still emitted a notdec.register.userop.packss* placeholder") &&
         expect(smaxCount == 2 && sminCount == 2,
                "packss did not clamp both input vectors with llvm.smax/llvm.smin") &&
         expect(boundsOk, "packss saturated to the wrong lane range") &&
         expect(truncCount == 2,
                "packss did not truncate both clamped vectors to the narrow lane type") &&
         expect(shuffleCount == 1 && shuffleMaskOk,
                "packss did not concatenate dst/src lanes in order with shufflevector") &&
         expect(resultBitCastCount == 1,
                "packss did not bitcast the packed vector back to the original width") &&
         expect(foldedMatches,
                "packss constant-folded result does not match the expected saturated bit pattern");
}

// packssdw(128-bit): i32 lanes +0x10000/-40000 saturate to 32767/-32768 while
// in-range lanes are preserved; concatenation order is dst lanes then src lanes.
bool testPackssdw128BitLowersToVectorSemantics() {
  return runPackedSaturateCase(
      {"packssdw_128bit", 131, "packssdw", 16, 4,
       0xffff63c000010000ULL, 0xffffffff00000001ULL,
       0xffffcfc700001234ULL, 0x00007fffffff8000ULL,
       0xffff000180007fffULL, 0x7fff8000cfc71234ULL});
}

bool testPackssdw64BitLowersToVectorSemantics() {
  return runPackedSaturateCase(
      {"packssdw_64bit", 131, "packssdw", 8, 4,
       0xffff63c000010000ULL, 0,
       0xffffcfc700001234ULL, 0,
       0xcfc7123480007fffULL, 0});
}

// packsswb(128-bit): i16 lanes 200/-200 saturate to 127/-128; also covers
// both bounds and in-range preservation across all 8 dst + 8 src lanes.
bool testPacksswb128BitLowersToVectorSemantics() {
  return runPackedSaturateCase(
      {"packsswb_128bit", 130, "packsswb", 16, 2,
       0xffff002aff3800c8ULL, 0xff80007f80007fffULL,
       0xfffe0000fc1803e8ULL, 0xff81007eff7f0080ULL,
       0x807f807fff2a807fULL, 0x817e807ffe00807fULL});
}

bool testPacksswb64BitLowersToVectorSemantics() {
  return runPackedSaturateCase(
      {"packsswb_64bit", 130, "packsswb", 8, 2,
       0xff80007fff3800c8ULL, 0,
       0xfc1803e8ffff002aULL, 0,
       0x807fff2a807f807fULL, 0});
}

bool testPackssMalformedShapeFallsBackToUnknownUserOp() {
  struct Case {
    const char *functionName;
    bool includeSource;
    uint32_t sourceSize;
    const char *expectedPlaceholder;
  };
  const Case cases[] = {
      {"packssdw_width_mismatch", true, 4,
       "notdec.register.userop.packssdw.i64.i64.i32"},
      {"packssdw_missing_source", false, 0,
       "notdec.register.userop.packssdw.i64.i64"},
  };
  for (const Case &testCase : cases) {
    llvm::LLVMContext context;
    notdec::bin2llvm::PcodeProgram program;
    addX64Registers(program);
    program.UserOpNames.resize(216);
    program.UserOpNames[131] = "packssdw";

    notdec::bin2llvm::PcodeOpView callOther;
    callOther.Address = 0x2000;
    callOther.InstructionSize = 4;
    callOther.Opcode = notdec::bin2llvm::PcodeOpcode::CallOther;
    callOther.OpcodeName = "CALLOTHER";
    callOther.Output = uniqueVarnode(0x100, 8);
    callOther.Inputs.push_back(constVarnode(131, 4));
    callOther.Inputs.push_back(constVarnode(0x1234, 8));
    if (testCase.includeSource) {
      callOther.Inputs.push_back(
          constVarnode(0x56, testCase.sourceSize));
    }
    program.Ops.push_back(callOther);
    program.Ops.push_back(returnOp(0x2004));

    notdec::bin2llvm::PcodeLoweringConfig config;
    config.EntryFunctionName = testCase.functionName;
    std::string errorMessage;
    std::unique_ptr<llvm::Module> module =
        notdec::bin2llvm::buildPcodeModule(context, program, config,
                                           errorMessage);
    if (!expect(module != nullptr, errorMessage)) {
      return false;
    }
    bool hasVectorLowering = false;
    for (llvm::Function &candidate : *module) {
      for (llvm::BasicBlock &block : candidate) {
        for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
          if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
            llvm::Intrinsic::ID id = call->getIntrinsicID();
            hasVectorLowering |=
                id == llvm::Intrinsic::smax || id == llvm::Intrinsic::smin;
          }
          hasVectorLowering |=
              llvm::isa<llvm::ShuffleVectorInst>(&instruction);
        }
      }
    }
    bool ok = expect(
                  module->getFunction(testCase.expectedPlaceholder) != nullptr,
                  "malformed packss did not fall back to the unknown userop placeholder") &&
              expect(!hasVectorLowering,
                     "malformed packss still emitted vector lowering") &&
              expect(!llvm::verifyModule(*module, &llvm::errs()),
                     "module failed verifier after malformed packss fallback");
    if (!ok) {
      return false;
    }
  }
  return true;
}

struct PshuflwCase {
  const char *functionName;
  uint8_t imm8;
  uint64_t dstLow;
  uint64_t dstHigh;
  uint64_t srcLow;
  uint64_t srcHigh;
  uint64_t expectedLow;
  uint64_t expectedHigh;
};

bool runPshuflwCase(const PshuflwCase &testCase) {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.UserOpNames.resize(216);
  program.UserOpNames[155] = "pshuflw";

  const notdec::bin2llvm::VarnodeView dst = uniqueVarnode(0x100, 16);
  const notdec::bin2llvm::VarnodeView src = uniqueVarnode(0x140, 16);
  const notdec::bin2llvm::VarnodeView out = uniqueVarnode(0x180, 16);
  appendPackedConstant(program, dst, 16, testCase.dstLow, testCase.dstHigh);

  notdec::bin2llvm::PcodeOpView callOther;
  callOther.Address = 0x2000;
  callOther.InstructionSize = 4;
  callOther.Opcode = notdec::bin2llvm::PcodeOpcode::CallOther;
  callOther.OpcodeName = "CALLOTHER";
  callOther.Output = out;
  callOther.Inputs.push_back(constVarnode(155, 4));
  callOther.Inputs.push_back(dst);
  callOther.Inputs.push_back(src);
  callOther.Inputs.push_back(constVarnode(testCase.imm8, 8));
  program.Ops.push_back(callOther);
  program.Ops.push_back(returnOp(0x2004));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = testCase.functionName;
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "pshuflw function is missing")) {
    return false;
  }
  const bool verified = !llvm::verifyModule(*module, &llvm::errs());

  bool hasPlaceholder = false;
  for (llvm::Function &candidate : *module) {
    hasPlaceholder |=
        candidate.getName().contains("notdec.register.userop.pshuflw");
  }

  auto *wordVectorType = llvm::FixedVectorType::get(
      llvm::IntegerType::get(context, 16), 8);
  auto *resultType = llvm::IntegerType::get(context, 128);

  std::vector<int> expectedMask = {
      static_cast<int>(testCase.imm8 & 3),
      static_cast<int>((testCase.imm8 >> 2) & 3),
      static_cast<int>((testCase.imm8 >> 4) & 3),
      static_cast<int>((testCase.imm8 >> 6) & 3),
      4,
      5,
      6,
      7};

  llvm::BitCastInst *srcBitCast = nullptr;
  llvm::ShuffleVectorInst *shuffle = nullptr;
  llvm::BitCastInst *resultBitCast = nullptr;
  bool shuffleMaskOk = false;
  bool shufflePoisonOk = false;
  unsigned shuffleCount = 0;
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
      if (auto *shuffleInst =
              llvm::dyn_cast<llvm::ShuffleVectorInst>(&instruction)) {
        ++shuffleCount;
        shuffle = shuffleInst;
        shufflePoisonOk =
            llvm::isa<llvm::PoisonValue>(shuffleInst->getOperand(1));
        llvm::ArrayRef<int> mask = shuffleInst->getShuffleMask();
        bool maskOk = shuffleInst->getType() == wordVectorType &&
                      mask.size() == expectedMask.size();
        for (size_t lane = 0; maskOk && lane < mask.size(); ++lane) {
          maskOk = mask[lane] == expectedMask[lane];
        }
        shuffleMaskOk |= maskOk;
      }
      if (auto *bitCast = llvm::dyn_cast<llvm::BitCastInst>(&instruction)) {
        if (bitCast->getOperand(0)->getType() == resultType &&
            bitCast->getType() == wordVectorType) {
          srcBitCast = bitCast;
        }
        if (bitCast->getOperand(0)->getType() == wordVectorType &&
            bitCast->getType() == resultType) {
          resultBitCast = bitCast;
        }
      }
    }
  }

  const bool srcBitCastOk = srcBitCast != nullptr;
  const bool resultBitCastOk = resultBitCast != nullptr;
  const bool shuffleOperandsOk =
      srcBitCastOk && shuffle != nullptr &&
      shuffle->getOperand(0) == srcBitCast &&
      resultBitCastOk && resultBitCast->getOperand(0) == shuffle;
  llvm::Constant *folded = nullptr;
  bool foldedMatches = false;
  if (shuffleOperandsOk) {
    // Substitute the concrete src constant into the emitted shuffle chain and
    // constant-fold it to check the exact shuffled bit pattern.
    srcBitCast->setOperand(
        0, llvm::ConstantInt::get(
               resultType,
               packedExpectedBits(128, testCase.srcLow, testCase.srcHigh)));
    folded = foldFunctionOutput(*function, resultBitCast);
    if (auto *foldedInt = llvm::dyn_cast_or_null<llvm::ConstantInt>(folded)) {
      llvm::APInt expected =
          packedExpectedBits(128, testCase.expectedLow, testCase.expectedHigh);
      foldedMatches = foldedInt->getValue() == expected;
    }
  }

  return expect(verified, "module failed verifier after pshuflw lowering") &&
         expect(!hasPlaceholder,
                "pshuflw still emitted a notdec.register.userop.pshuflw "
                "placeholder") &&
         expect(srcBitCastOk,
                "pshuflw did not bitcast the source to <8 x i16>") &&
         expect(shuffleCount == 1 && shuffleMaskOk,
                "pshuflw did not emit the expected <8 x i16> shufflevector") &&
         expect(shufflePoisonOk,
                "pshuflw shufflevector did not use a poison second operand") &&
         expect(shuffleOperandsOk,
                "pshuflw shuffle chain did not connect src bitcast, "
                "shufflevector and result bitcast") &&
         expect(resultBitCastOk,
                "pshuflw did not bitcast the shuffled vector back to i128") &&
         expect(foldedMatches,
                "pshuflw constant-folded result does not match the expected "
                "bit pattern");
}

// pshuflw imm8=0x00 broadcasts src word 0 across the low four words while the
// high four words come from src high half (src != dst).
bool testPshuflwBroadcastLowWord() {
  return runPshuflwCase(
      {"pshuflw_broadcast", 0x00,
       0x4444333322221111ULL, 0x8888777766665555ULL,
       0x4000300020001000ULL, 0xd000c000b000a000ULL,
       0x1000100010001000ULL, 0xd000c000b000a000ULL});
}

// pshuflw imm8=0x1b reverses the low four src words: mask [3,2,1,0,4,5,6,7].
bool testPshuflwReverseLowWords() {
  return runPshuflwCase(
      {"pshuflw_reverse", 0x1b,
       0x4444333322221111ULL, 0x8888777766665555ULL,
       0x4000300020001000ULL, 0xd000c000b000a000ULL,
       0x1000200030004000ULL, 0xd000c000b000a000ULL});
}

// pshuflw imm8=0xb1 exercises imm8[7:6]=0b10 for lane 3:
// bits[7:6]=2, bits[5:4]=3, bits[3:2]=0, bits[1:0]=1 -> mask [1,0,3,2,4,5,6,7].
bool testPshuflwImm8HighBitsSelectChannels() {
  return runPshuflwCase(
      {"pshuflw_high_bits", 0xb1,
       0x4444333322221111ULL, 0x8888777766665555ULL,
       0x4000300020001000ULL, 0xd000c000b000a000ULL,
       0x3000400010002000ULL, 0xd000c000b000a000ULL});
}

bool testPshuflwMalformedShapeFallsBackToUnknownUserOp() {
  struct Case {
    const char *functionName;
    uint32_t outputSize;
    uint32_t dstSize;
    uint32_t srcSize;
    bool includeImm;
    bool immIsConstant;
    uint32_t immSize;
    const char *expectedPlaceholder;
    unsigned expectedUnknownCalls;
  };
  const Case cases[] = {
      {"pshuflw_nonconstant_imm", 16, 16, 16, true, false, 8,
       "notdec.register.userop.pshuflw.i128.i128.i128.i64", 1},
      {"pshuflw_output_width_mismatch", 8, 16, 16, true, true, 8,
       "notdec.register.userop.pshuflw.i64.i128.i128.i64", 0},
      {"pshuflw_dst_width_mismatch", 16, 8, 16, true, true, 8,
       "notdec.register.userop.pshuflw.i128.i64.i128.i64", 0},
      {"pshuflw_src_width_mismatch", 16, 16, 8, true, true, 8,
       "notdec.register.userop.pshuflw.i128.i128.i64.i64", 0},
      {"pshuflw_missing_imm", 16, 16, 16, false, true, 0,
       "notdec.register.userop.pshuflw.i128.i128.i128", 0},
  };
  for (const Case &testCase : cases) {
    llvm::LLVMContext context;
    notdec::bin2llvm::PcodeProgram program;
    addX64Registers(program);
    program.UserOpNames.resize(216);
    program.UserOpNames[155] = "pshuflw";

    const notdec::bin2llvm::VarnodeView dst =
        uniqueVarnode(0x100, testCase.dstSize);
    const notdec::bin2llvm::VarnodeView src =
        uniqueVarnode(0x140, testCase.srcSize);
    // Materialize dst/src so the only notdec.unknown call can come from the
    // non-constant imm operand, making speculative reads directly observable.
    appendPackedConstant(program, dst, testCase.dstSize, 0, 0);
    appendPackedConstant(program, src, testCase.srcSize, 0, 0);

    notdec::bin2llvm::PcodeOpView callOther;
    callOther.Address = 0x2000;
    callOther.InstructionSize = 4;
    callOther.Opcode = notdec::bin2llvm::PcodeOpcode::CallOther;
    callOther.OpcodeName = "CALLOTHER";
    callOther.Output = uniqueVarnode(0x180, testCase.outputSize);
    callOther.Inputs.push_back(constVarnode(155, 4));
    callOther.Inputs.push_back(dst);
    callOther.Inputs.push_back(src);
    if (testCase.includeImm) {
      callOther.Inputs.push_back(
          testCase.immIsConstant
              ? constVarnode(0x1b, testCase.immSize)
              : uniqueVarnode(0x300, testCase.immSize));
    }
    program.Ops.push_back(callOther);
    program.Ops.push_back(returnOp(0x2004));

    notdec::bin2llvm::PcodeLoweringConfig config;
    config.EntryFunctionName = testCase.functionName;
    std::string errorMessage;
    std::unique_ptr<llvm::Module> module =
        notdec::bin2llvm::buildPcodeModule(context, program, config,
                                           errorMessage);
    if (!expect(module != nullptr, errorMessage)) {
      return false;
    }
    bool hasVectorLowering = false;
    unsigned unknownCalls = 0;
    unsigned deadUnknownCalls = 0;
    for (llvm::Function &candidate : *module) {
      for (llvm::BasicBlock &block : candidate) {
        for (llvm::Instruction &instruction :
             block.instructionsWithoutDebug()) {
          hasVectorLowering |=
              llvm::isa<llvm::ShuffleVectorInst>(&instruction);
          auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
          if (call != nullptr && call->getCalledFunction() != nullptr &&
              call->getCalledFunction()->getName().starts_with(
                  "notdec.unknown")) {
            ++unknownCalls;
            deadUnknownCalls += call->use_empty() ? 1 : 0;
          }
        }
      }
    }
    bool ok =
        expect(
            module->getFunction(testCase.expectedPlaceholder) != nullptr,
            "malformed pshuflw did not fall back to the unknown userop "
            "placeholder") &&
        expect(!hasVectorLowering,
               "malformed pshuflw still emitted vector lowering") &&
        expect(unknownCalls == testCase.expectedUnknownCalls &&
                   unknownCalls <= 1,
               "malformed pshuflw emitted unexpected notdec.unknown calls") &&
        expect(deadUnknownCalls == 0,
               "malformed pshuflw emitted a dead notdec.unknown call") &&
        expect(!llvm::verifyModule(*module, &llvm::errs()),
               "module failed verifier after malformed pshuflw fallback");
    if (!ok) {
      return false;
    }
  }
  return true;
}

bool testPshuflwNameMismatchFallsBackToUnknownUserOp() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.UserOpNames.resize(216);
  program.UserOpNames[155] = "NEON_fcmgt";

  notdec::bin2llvm::PcodeOpView callOther;
  callOther.Address = 0x2000;
  callOther.InstructionSize = 4;
  callOther.Opcode = notdec::bin2llvm::PcodeOpcode::CallOther;
  callOther.OpcodeName = "CALLOTHER";
  callOther.Output = uniqueVarnode(0x180, 16);
  callOther.Inputs.push_back(constVarnode(155, 4));
  callOther.Inputs.push_back(uniqueVarnode(0x100, 16));
  callOther.Inputs.push_back(uniqueVarnode(0x140, 16));
  callOther.Inputs.push_back(constVarnode(0x1b, 8));
  program.Ops.push_back(callOther);
  program.Ops.push_back(returnOp(0x2004));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "pshuflw_neon_fcmgt_name_mismatch";
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "mismatched userop function is missing")) {
    return false;
  }
  bool hasVectorLowering = false;
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
      hasVectorLowering |= llvm::isa<llvm::ShuffleVectorInst>(&instruction);
    }
  }
  return expect(
             module->getFunction(
                 "notdec.register.userop.NEON_fcmgt.i128.i128.i128.i64") !=
                 nullptr,
             "NEON_fcmgt at userop index 155 must not be lowered as pshuflw") &&
         expect(!hasVectorLowering,
                "NEON_fcmgt at userop index 155 emitted pshuflw vector "
                "lowering") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after NEON_fcmgt name mismatch");
}

struct PshufhwCase {
  const char *functionName;
  uint8_t imm8;
  uint64_t dstLow;
  uint64_t dstHigh;
  uint64_t srcLow;
  uint64_t srcHigh;
  uint64_t expectedLow;
  uint64_t expectedHigh;
};

bool runPshufhwCase(const PshufhwCase &testCase) {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.UserOpNames.resize(216);
  program.UserOpNames[154] = "pshufhw";

  const notdec::bin2llvm::VarnodeView dst = uniqueVarnode(0x100, 16);
  const notdec::bin2llvm::VarnodeView src = uniqueVarnode(0x140, 16);
  const notdec::bin2llvm::VarnodeView out = uniqueVarnode(0x180, 16);
  appendPackedConstant(program, dst, 16, testCase.dstLow, testCase.dstHigh);

  notdec::bin2llvm::PcodeOpView callOther;
  callOther.Address = 0x2000;
  callOther.InstructionSize = 4;
  callOther.Opcode = notdec::bin2llvm::PcodeOpcode::CallOther;
  callOther.OpcodeName = "CALLOTHER";
  callOther.Output = out;
  callOther.Inputs.push_back(constVarnode(154, 4));
  callOther.Inputs.push_back(dst);
  callOther.Inputs.push_back(src);
  callOther.Inputs.push_back(constVarnode(testCase.imm8, 8));
  program.Ops.push_back(callOther);
  program.Ops.push_back(returnOp(0x2004));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = testCase.functionName;
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "pshufhw function is missing")) {
    return false;
  }
  const bool verified = !llvm::verifyModule(*module, &llvm::errs());

  bool hasPlaceholder = false;
  for (llvm::Function &candidate : *module) {
    hasPlaceholder |=
        candidate.getName().contains("notdec.register.userop.pshufhw");
  }

  auto *wordVectorType = llvm::FixedVectorType::get(
      llvm::IntegerType::get(context, 16), 8);
  auto *resultType = llvm::IntegerType::get(context, 128);

  std::vector<int> expectedMask = {
      0,
      1,
      2,
      3,
      4 + static_cast<int>(testCase.imm8 & 3),
      4 + static_cast<int>((testCase.imm8 >> 2) & 3),
      4 + static_cast<int>((testCase.imm8 >> 4) & 3),
      4 + static_cast<int>((testCase.imm8 >> 6) & 3)};

  llvm::BitCastInst *srcBitCast = nullptr;
  llvm::ShuffleVectorInst *shuffle = nullptr;
  llvm::BitCastInst *resultBitCast = nullptr;
  bool shuffleMaskOk = false;
  bool shufflePoisonOk = false;
  unsigned shuffleCount = 0;
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
      if (auto *shuffleInst =
              llvm::dyn_cast<llvm::ShuffleVectorInst>(&instruction)) {
        ++shuffleCount;
        shuffle = shuffleInst;
        shufflePoisonOk =
            llvm::isa<llvm::PoisonValue>(shuffleInst->getOperand(1));
        llvm::ArrayRef<int> mask = shuffleInst->getShuffleMask();
        bool maskOk = shuffleInst->getType() == wordVectorType &&
                      mask.size() == expectedMask.size();
        for (size_t lane = 0; maskOk && lane < mask.size(); ++lane) {
          maskOk = mask[lane] == expectedMask[lane];
        }
        shuffleMaskOk |= maskOk;
      }
      if (auto *bitCast = llvm::dyn_cast<llvm::BitCastInst>(&instruction)) {
        if (bitCast->getOperand(0)->getType() == resultType &&
            bitCast->getType() == wordVectorType) {
          srcBitCast = bitCast;
        }
        if (bitCast->getOperand(0)->getType() == wordVectorType &&
            bitCast->getType() == resultType) {
          resultBitCast = bitCast;
        }
      }
    }
  }

  const bool srcBitCastOk = srcBitCast != nullptr;
  const bool resultBitCastOk = resultBitCast != nullptr;
  const bool shuffleOperandsOk =
      srcBitCastOk && shuffle != nullptr &&
      shuffle->getOperand(0) == srcBitCast &&
      resultBitCastOk && resultBitCast->getOperand(0) == shuffle;
  llvm::Constant *folded = nullptr;
  bool foldedMatches = false;
  uint64_t foldedLow = 0;
  uint64_t foldedHigh = 0;
  if (shuffleOperandsOk) {
    // Substitute the concrete src constant into the emitted shuffle chain and
    // constant-fold it to check the exact shuffled bit pattern.
    srcBitCast->setOperand(
        0, llvm::ConstantInt::get(
               resultType,
               packedExpectedBits(128, testCase.srcLow, testCase.srcHigh)));
    folded = foldFunctionOutput(*function, resultBitCast);
    if (auto *foldedInt = llvm::dyn_cast_or_null<llvm::ConstantInt>(folded)) {
      llvm::APInt expected =
          packedExpectedBits(128, testCase.expectedLow, testCase.expectedHigh);
      foldedMatches = foldedInt->getValue() == expected;
      foldedLow = foldedInt->getValue().extractBitsAsZExtValue(64, 0);
      foldedHigh = foldedInt->getValue().extractBitsAsZExtValue(64, 64);
    }
  }

  return expect(verified, "module failed verifier after pshufhw lowering") &&
         expect(!hasPlaceholder,
                "pshufhw still emitted a notdec.register.userop.pshufhw "
                "placeholder") &&
         expect(srcBitCastOk,
                "pshufhw did not bitcast the source to <8 x i16>") &&
         expect(shuffleCount == 1 && shuffleMaskOk,
                "pshufhw did not emit the expected <8 x i16> shufflevector") &&
         expect(shufflePoisonOk,
                "pshufhw shufflevector did not use a poison second operand") &&
         expect(shuffleOperandsOk,
                "pshufhw shuffle chain did not connect src bitcast, "
                "shufflevector and result bitcast") &&
         expect(resultBitCastOk,
                "pshufhw did not bitcast the shuffled vector back to i128") &&
         expect(foldedMatches,
                "pshufhw constant-folded result does not match the expected "
                "bit pattern") &&
         expect(foldedLow == testCase.srcLow && foldedLow != testCase.dstLow,
                "pshufhw low 64 bits did not come unchanged from src and "
                "differ from old dst") &&
         expect(foldedHigh == testCase.expectedHigh &&
                    foldedHigh != testCase.dstHigh,
                "pshufhw high four words were not reordered exactly from src "
                "high half");
}

// pshufhw imm8=0x1b reverses the high four src words: mask [0,1,2,3,7,6,5,4],
// while the low four words come unchanged from src (src != dst).
bool testPshufhwReverseHighWords() {
  return runPshufhwCase(
      {"pshufhw_reverse", 0x1b,
       0x4444333322221111ULL, 0x8888777766665555ULL,
       0x4000300020001000ULL, 0xd000c000b000a000ULL,
       0x4000300020001000ULL, 0xa000b000c000d000ULL});
}

// pshufhw imm8=0xb1 exercises imm8[7:6]=0b10 for lane 7:
// bits[7:6]=2, bits[5:4]=3, bits[3:2]=0, bits[1:0]=1 -> mask [0,1,2,3,5,4,7,6].
bool testPshufhwImm8HighBitsSelectChannels() {
  return runPshufhwCase(
      {"pshufhw_high_bits", 0xb1,
       0x4444333322221111ULL, 0x8888777766665555ULL,
       0x4000300020001000ULL, 0xd000c000b000a000ULL,
       0x4000300020001000ULL, 0xc000d000a000b000ULL});
}

bool testPshufhwMalformedShapeFallsBackToUnknownUserOp() {
  struct Case {
    const char *functionName;
    uint32_t outputSize;
    uint32_t dstSize;
    uint32_t srcSize;
    bool includeImm;
    bool immIsConstant;
    uint32_t immSize;
    const char *expectedPlaceholder;
    unsigned expectedUnknownCalls;
  };
  const Case cases[] = {
      {"pshufhw_nonconstant_imm", 16, 16, 16, true, false, 8,
       "notdec.register.userop.pshufhw.i128.i128.i128.i64", 1},
      {"pshufhw_output_width_mismatch", 8, 16, 16, true, true, 8,
       "notdec.register.userop.pshufhw.i64.i128.i128.i64", 0},
      {"pshufhw_dst_width_mismatch", 16, 8, 16, true, true, 8,
       "notdec.register.userop.pshufhw.i128.i64.i128.i64", 0},
      {"pshufhw_src_width_mismatch", 16, 16, 8, true, true, 8,
       "notdec.register.userop.pshufhw.i128.i128.i64.i64", 0},
      {"pshufhw_missing_imm", 16, 16, 16, false, true, 0,
       "notdec.register.userop.pshufhw.i128.i128.i128", 0},
  };
  for (const Case &testCase : cases) {
    llvm::LLVMContext context;
    notdec::bin2llvm::PcodeProgram program;
    addX64Registers(program);
    program.UserOpNames.resize(216);
    program.UserOpNames[154] = "pshufhw";

    const notdec::bin2llvm::VarnodeView dst =
        uniqueVarnode(0x100, testCase.dstSize);
    const notdec::bin2llvm::VarnodeView src =
        uniqueVarnode(0x140, testCase.srcSize);
    // Materialize dst/src so the only notdec.unknown call can come from the
    // non-constant imm operand, making speculative reads directly observable.
    appendPackedConstant(program, dst, testCase.dstSize, 0, 0);
    appendPackedConstant(program, src, testCase.srcSize, 0, 0);

    notdec::bin2llvm::PcodeOpView callOther;
    callOther.Address = 0x2000;
    callOther.InstructionSize = 4;
    callOther.Opcode = notdec::bin2llvm::PcodeOpcode::CallOther;
    callOther.OpcodeName = "CALLOTHER";
    callOther.Output = uniqueVarnode(0x180, testCase.outputSize);
    callOther.Inputs.push_back(constVarnode(154, 4));
    callOther.Inputs.push_back(dst);
    callOther.Inputs.push_back(src);
    if (testCase.includeImm) {
      callOther.Inputs.push_back(
          testCase.immIsConstant
              ? constVarnode(0x1b, testCase.immSize)
              : uniqueVarnode(0x300, testCase.immSize));
    }
    program.Ops.push_back(callOther);
    program.Ops.push_back(returnOp(0x2004));

    notdec::bin2llvm::PcodeLoweringConfig config;
    config.EntryFunctionName = testCase.functionName;
    std::string errorMessage;
    std::unique_ptr<llvm::Module> module =
        notdec::bin2llvm::buildPcodeModule(context, program, config,
                                           errorMessage);
    if (!expect(module != nullptr, errorMessage)) {
      return false;
    }
    bool hasVectorLowering = false;
    unsigned unknownCalls = 0;
    unsigned deadUnknownCalls = 0;
    for (llvm::Function &candidate : *module) {
      for (llvm::BasicBlock &block : candidate) {
        for (llvm::Instruction &instruction :
             block.instructionsWithoutDebug()) {
          hasVectorLowering |=
              llvm::isa<llvm::ShuffleVectorInst>(&instruction);
          auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
          if (call != nullptr && call->getCalledFunction() != nullptr &&
              call->getCalledFunction()->getName().starts_with(
                  "notdec.unknown")) {
            ++unknownCalls;
            deadUnknownCalls += call->use_empty() ? 1 : 0;
          }
        }
      }
    }
    bool ok =
        expect(
            module->getFunction(testCase.expectedPlaceholder) != nullptr,
            "malformed pshufhw did not fall back to the unknown userop "
            "placeholder") &&
        expect(!hasVectorLowering,
               "malformed pshufhw still emitted vector lowering") &&
        expect(unknownCalls == testCase.expectedUnknownCalls &&
                   unknownCalls <= 1,
               "malformed pshufhw emitted unexpected notdec.unknown calls") &&
        expect(deadUnknownCalls == 0,
               "malformed pshufhw emitted a dead notdec.unknown call") &&
        expect(!llvm::verifyModule(*module, &llvm::errs()),
               "module failed verifier after malformed pshufhw fallback");
    if (!ok) {
      return false;
    }
  }
  return true;
}

bool testPshufhwNameMismatchFallsBackToUnknownUserOp() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.UserOpNames.resize(216);
  program.UserOpNames[154] = "NEON_fcmgt";

  notdec::bin2llvm::PcodeOpView callOther;
  callOther.Address = 0x2000;
  callOther.InstructionSize = 4;
  callOther.Opcode = notdec::bin2llvm::PcodeOpcode::CallOther;
  callOther.OpcodeName = "CALLOTHER";
  callOther.Output = uniqueVarnode(0x180, 16);
  callOther.Inputs.push_back(constVarnode(154, 4));
  callOther.Inputs.push_back(uniqueVarnode(0x100, 16));
  callOther.Inputs.push_back(uniqueVarnode(0x140, 16));
  callOther.Inputs.push_back(constVarnode(0x1b, 8));
  program.Ops.push_back(callOther);
  program.Ops.push_back(returnOp(0x2004));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "pshufhw_neon_fcmgt_name_mismatch";
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "mismatched userop function is missing")) {
    return false;
  }
  bool hasVectorLowering = false;
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
      hasVectorLowering |= llvm::isa<llvm::ShuffleVectorInst>(&instruction);
    }
  }
  return expect(
             module->getFunction(
                 "notdec.register.userop.NEON_fcmgt.i128.i128.i128.i64") !=
                 nullptr,
             "NEON_fcmgt at userop index 154 must not be lowered as pshufhw") &&
         expect(!hasVectorLowering,
                "NEON_fcmgt at userop index 154 emitted pshufhw vector "
                "lowering") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after NEON_fcmgt name mismatch");
}

bool testUnreachablePcodeBlocksAreRemoved() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(returnOp(0x1000));
  program.Ops.push_back(returnOp(0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "unreachable_blocks";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "lowered function is missing")) {
    return false;
  }

  bool hasEntry = false;
  bool hasReachableBlock = false;
  bool hasUnreachableBlock = false;
  for (llvm::BasicBlock &block : *function) {
    hasEntry |= block.getName() == "entry";
    hasReachableBlock |= block.getName() == "bb_1000";
    hasUnreachableBlock |= block.getName() == "bb_2000";
  }

  return expect(hasEntry, "entry block was removed") &&
         expect(hasReachableBlock, "reachable p-code block was removed") &&
         expect(!hasUnreachableBlock, "unreachable p-code block remains") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after p-code lowering");
}

bool testExternalTailBranchWithoutLocalBlock() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(branchOp(0x1000, 0x5450));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "external_tail_branch";
  config.AddressResolver.addExternalPltStub(0x5450, "free");

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  llvm::Function *freeDecl = module->getFunction("free");
  if (!expect(function != nullptr, "tail branch function is missing") ||
      !expect(freeDecl != nullptr, "external tail callee is missing")) {
    return false;
  }

  bool hasTailCall = false;
  bool hasTargetBlock = false;
  for (llvm::BasicBlock &block : *function) {
    hasTargetBlock |= block.getName() == "bb_5450";
    for (llvm::Instruction &inst : block) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      hasTailCall |= call != nullptr && call->getCalledFunction() == freeDecl &&
                     call->isTailCall();
    }
  }

  return expect(hasTailCall, "external tail branch did not emit tail call") &&
         expect(!hasTargetBlock, "external tail branch created target block") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after external tail branch lowering");
}

bool testInternalTailBranchWithoutLocalBlock() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(branchOp(0x1000, 0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "internal_tail_branch";
  config.AddressResolver.addInternalFunction(0x2000, "notdec_native_2000");
  config.BlockRanges.emplace(0x1000, 0x1001);

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  llvm::Function *callee = module->getFunction("notdec_native_2000");
  if (!expect(function != nullptr, "tail branch function is missing") ||
      !expect(callee != nullptr, "internal tail callee is missing")) {
    return false;
  }

  bool hasTailCall = false;
  bool hasTargetBlock = false;
  for (llvm::BasicBlock &block : *function) {
    hasTargetBlock |= block.getName() == "bb_2000";
    for (llvm::Instruction &inst : block) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      hasTailCall |= call != nullptr && call->getCalledFunction() == callee &&
                     call->isTailCall();
    }
  }

  return expect(hasTailCall, "internal tail branch did not emit tail call") &&
         expect(!hasTargetBlock, "internal tail branch created target block") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after internal tail branch lowering");
}

bool testInternalConditionalTailBranchWithoutLocalBlock() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(cbranchOp(0x1000, 0x2000));
  program.Ops.push_back(returnOp(0x3000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "internal_conditional_tail_branch";
  config.EntryAddress = 0x1000;
  config.AddressResolver.addInternalFunction(0x2000, "notdec_native_2000");
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x3000, 0x3001);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{0x3000});
  config.BlockSuccessors.emplace(0x3000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  llvm::Function *callee = module->getFunction("notdec_native_2000");
  if (!expect(function != nullptr,
              "conditional tail branch function is missing") ||
      !expect(callee != nullptr, "conditional tail callee is missing")) {
    return false;
  }

  bool hasTailCall = false;
  bool hasTargetBlock = false;
  for (llvm::BasicBlock &block : *function) {
    hasTargetBlock |= block.getName() == "bb_2000";
    for (llvm::Instruction &inst : block) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      hasTailCall |= call != nullptr && call->getCalledFunction() == callee &&
                     call->isTailCall();
    }
  }

  return expect(hasTailCall,
                "internal conditional tail branch did not emit tail call") &&
         expect(!hasTargetBlock,
                "internal conditional tail branch created target block") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after conditional tail branch lowering");
}

bool testNativeBlockRangeIsRequired() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(returnOp(0x1000));
  program.Ops.push_back(returnOp(0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "missing_native_block_range";
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{0x2000});
  config.BlockRanges.emplace(0x1000, 0x1001);

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr, "module should fail without full block ranges") &&
         expect(errorMessage.find("outside native block ranges") !=
                    std::string::npos,
                "missing block range error was not reported");
}

bool testNativeEntryAddressChoosesEntryBlock() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(returnOp(0x2000));
  program.Ops.push_back(returnOp(0x1000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_entry_address";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x2000, 0x2001);
  config.BlockRanges.emplace(0x1000, 0x1001);

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "native entry function is missing")) {
    return false;
  }

  llvm::BasicBlock &entry = function->getEntryBlock();
  auto *branch = llvm::dyn_cast<llvm::BranchInst>(entry.getTerminator());
  if (!expect(branch != nullptr && branch->isUnconditional(),
              "lowered entry block is not an unconditional branch")) {
    return false;
  }

  return expect(branch->getSuccessor(0)->getName() == "bb_1000",
                "native entry address did not select the entry block") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after native entry selection");
}

bool testNativeDirectBranchOutsideRangesBecomesTailCall() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(branchOp(0x1000, 0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_outside_direct_branch";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  llvm::Function *callee = module->getFunction("notdec_native_2000");
  if (!expect(function != nullptr, "outside branch function is missing") ||
      !expect(callee != nullptr, "outside branch callee is missing")) {
    return false;
  }

  bool hasTailCall = false;
  bool hasTargetBlock = false;
  for (llvm::BasicBlock &block : *function) {
    hasTargetBlock |= block.getName() == "bb_2000";
    for (llvm::Instruction &inst : block) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      hasTailCall |= call != nullptr && call->getCalledFunction() == callee &&
                     call->isTailCall();
    }
  }

  return expect(hasTailCall, "outside direct branch did not emit tail call") &&
         expect(!hasTargetBlock, "outside direct branch created target block") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after outside direct branch lowering");
}

bool testNativeDirectBranchCanTargetEmptyBlock() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(branchOp(0x1000, 0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_empty_target";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2001);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{0x2000});
  config.BlockSuccessors.emplace(0x2000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "native empty target function is missing")) {
    return false;
  }

  bool hasEmptyTarget = false;
  for (llvm::BasicBlock &block : *function) {
    hasEmptyTarget |= block.getName() == "bb_2000";
  }

  return expect(hasEmptyTarget, "native empty target block was not emitted") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after native empty target lowering");
}

bool testNativeDirectBranchRequiresSuccessorFact() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(branchOp(0x1000, 0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_direct_missing_successor";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2001);
  config.BlockSuccessors.emplace(0x2000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "native direct branch without successor fact should fail") &&
         expect(errorMessage.find("missing successor facts") !=
                    std::string::npos,
                "missing direct branch successor facts error was not reported");
}

bool testNativeRelativeBranchRequiresSuccessorFact() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(relativeBranchOp(0x1000, 1));
  program.Ops.push_back(returnOp(0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_relative_missing_successor";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2001);
  config.BlockSuccessors.emplace(0x2000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "native relative branch without successor fact should fail") &&
         expect(errorMessage.find("missing successor facts") !=
                    std::string::npos,
                "missing relative branch successor facts error was not reported");
}

bool testNativeRelativeBranchRequiresNativeTargetBlock() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(relativeBranchOp(0x1000, 1));
  program.Ops.push_back(returnOp(0x2001));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_relative_missing_target_block";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2002);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{0x2001});
  config.BlockSuccessors.emplace(0x2000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "native relative branch to missing target block should fail") &&
         expect(errorMessage.find("missing a native block") !=
                    std::string::npos,
                "missing relative target block error was not reported");
}

bool testNativeEntryAddressCanTargetEmptyBlock() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(returnOp(0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_empty_entry";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2001);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{0x2000});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "native empty entry function is missing")) {
    return false;
  }

  llvm::BasicBlock &entry = function->getEntryBlock();
  auto *branch = llvm::dyn_cast<llvm::BranchInst>(entry.getTerminator());
  if (!expect(branch != nullptr && branch->isUnconditional(),
              "native empty entry did not lower to an entry branch")) {
    return false;
  }

  return expect(branch->getSuccessor(0)->getName() == "bb_1000",
                "native empty entry address did not select the empty block") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after native empty entry lowering");
}

bool testAllEmptyNativeBlockCanLower() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_all_empty_block";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr, "all-empty native function is missing")) {
    return false;
  }

  llvm::BasicBlock *nativeBlock = nullptr;
  for (llvm::BasicBlock &block : *function) {
    if (block.getName() == "bb_1000") {
      nativeBlock = &block;
      break;
    }
  }
  if (!expect(nativeBlock != nullptr, "all-empty native block was not emitted")) {
    return false;
  }

  return expect(llvm::isa<llvm::ReturnInst>(nativeBlock->getTerminator()),
                "all-empty native block did not lower to ret") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after all-empty native block lowering");
}

bool testNativeSuccessorRequiresKnownBlock() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(copyOp(0x1000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_missing_successor";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{0x2000});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "native successor to missing block should fail") &&
         expect(errorMessage.find("missing a native block") !=
                    std::string::npos,
                "missing native successor error was not reported");
}

bool testNativeMultipleSuccessorsRequireTerminator() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(copyOp(0x1000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_multiple_successors_without_terminator";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2001);
  config.BlockRanges.emplace(0x3000, 0x3001);
  config.BlockSuccessors.emplace(0x1000,
                                 std::vector<uint64_t>{0x2000, 0x3000});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "native block with multiple successors and no terminator "
                "should fail") &&
         expect(errorMessage.find("successors but no p-code terminator") !=
                    std::string::npos,
                "missing native terminator error was not reported");
}

bool testNativeFallthroughRequiresSuccessorFacts() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(copyOp(0x1000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_fallthrough_missing_successors";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "native fallthrough without successor facts should fail") &&
         expect(errorMessage.find("missing successor facts") !=
                    std::string::npos,
                "missing fallthrough successor facts error was not reported");
}

bool testEmptyNativeBlockRequiresSuccessorFacts() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(branchOp(0x1000, 0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_empty_missing_successors";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2001);

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "empty native block without successor facts should fail") &&
         expect(errorMessage.find("missing successor facts") !=
                    std::string::npos,
                "missing empty block successor facts error was not reported");
}

bool testNativeConditionalSuccessorsRequireTrueTarget() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(cbranchOp(0x1000, 0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_conditional_missing_true";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2001);
  config.BlockRanges.emplace(0x3000, 0x3001);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{0x3000});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "native conditional without true successor should fail") &&
         expect(errorMessage.find("missing successor 0x2000") !=
                    std::string::npos,
                "missing conditional true successor error was not reported");
}

bool testNativeConditionalRequiresSuccessorFacts() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(cbranchOp(0x1000, 0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_conditional_missing_successors";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2001);

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "native conditional without successor facts should fail") &&
         expect(errorMessage.find("missing successor facts") !=
                    std::string::npos,
                "missing successor facts error was not reported");
}

bool testNativeRelativeConditionalRequiresNativeTargetBlock() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(relativeCbranchOp(0x1000, 1));
  program.Ops.push_back(returnOp(0x2001));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_relative_conditional_missing_target_block";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2002);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{0x2001});
  config.BlockSuccessors.emplace(0x2000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "native relative conditional to missing target block should "
                "fail") &&
         expect(errorMessage.find("missing a native block") !=
                    std::string::npos,
                "missing relative conditional target block error was not "
                "reported");
}

bool testNativeConditionalOutsideTrueTargetAllowsFalseOnlySuccessor() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(cbranchOp(0x1000, 0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_conditional_outside_true";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x3000, 0x3001);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{0x3000});
  config.BlockSuccessors.emplace(0x3000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  llvm::Function *callee = module->getFunction("notdec_native_2000");
  if (!expect(function != nullptr,
              "outside true conditional function is missing") ||
      !expect(callee != nullptr, "outside true conditional callee is missing")) {
    return false;
  }

  bool hasTailCall = false;
  bool hasFalseTarget = false;
  for (llvm::BasicBlock &block : *function) {
    hasFalseTarget |= block.getName() == "bb_3000";
    for (llvm::Instruction &inst : block) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      hasTailCall |= call != nullptr && call->getCalledFunction() == callee &&
                     call->isTailCall();
    }
  }

  return expect(hasTailCall,
                "outside true conditional did not emit tail call") &&
         expect(hasFalseTarget,
                "outside true conditional did not keep false successor") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after outside true conditional");
}

bool testNativeInternalConditionalKeepsSkippedPcode() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(cbranchOp(0x1000, 0x1001));
  program.Ops.push_back(copyFromUnknownUniqueOp(0x1000));
  program.Ops.push_back(returnOp(0x1001));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_internal_conditional";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x1001, 0x1002);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{0x1001});
  config.BlockSuccessors.emplace(0x1001, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr,
              "internal conditional function is missing")) {
    return false;
  }

  bool hasInternalBlock = false;
  bool internalBlockHasCopyWork = false;
  bool entryBranchesToNativeSuccessor = false;
  bool entryBranchesToInternalBlock = false;
  for (llvm::BasicBlock &block : *function) {
    bool isInternalBlock =
        block.getName().starts_with("bb_1000") && block.getName() != "bb_1000";
    hasInternalBlock |= isInternalBlock;
    if (isInternalBlock) {
      for (llvm::Instruction &inst : block) {
        internalBlockHasCopyWork |= !inst.isTerminator();
      }
    }

    if (block.getName() == "bb_1000") {
      auto *branch = llvm::dyn_cast<llvm::BranchInst>(block.getTerminator());
      if (branch != nullptr && branch->isConditional()) {
        for (unsigned index = 0; index < branch->getNumSuccessors(); ++index) {
          llvm::StringRef name = branch->getSuccessor(index)->getName();
          entryBranchesToNativeSuccessor |= name == "bb_1001";
          entryBranchesToInternalBlock |=
              name.starts_with("bb_1000") && name != "bb_1000";
        }
      }
    }
  }

  return expect(hasInternalBlock,
                "native internal conditional did not create an internal block") &&
         expect(internalBlockHasCopyWork,
                "native internal conditional dropped skipped p-code") &&
         expect(entryBranchesToNativeSuccessor,
                "native internal conditional lost true native successor") &&
         expect(entryBranchesToInternalBlock,
                "native internal conditional lost false internal continuation") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after internal conditional lowering");
}

// CMOV 这类指令的内部跳转目标可能落在不产生 p-code 的填充上（例如块尾的
// nopl），目标地址既没有 p-code op 也没有内部块。它语义上等价于继续执行该
// native block 的唯一后继，不能因此把整个函数判成 CFG 不一致。
bool testNativeInternalConditionalTargetOnPaddingUsesBlockSuccessor() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(cbranchOp(0x1000, 0x1001));
  program.Ops.push_back(copyFromUnknownUniqueOp(0x1000));
  program.Ops.push_back(returnOp(0x1002));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_internal_conditional_padding";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1002);
  config.BlockRanges.emplace(0x1002, 0x1003);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{0x1002});
  config.BlockSuccessors.emplace(0x1002, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr,
              "internal conditional padding function is missing")) {
    return false;
  }

  bool entryBranchesToBlockEnd = false;
  bool hasInternalBlock = false;
  for (llvm::BasicBlock &block : *function) {
    if (block.getName() == "bb_1000") {
      auto *branch = llvm::dyn_cast<llvm::BranchInst>(block.getTerminator());
      if (branch != nullptr && branch->isConditional()) {
        for (unsigned index = 0; index < branch->getNumSuccessors(); ++index) {
          entryBranchesToBlockEnd |=
              branch->getSuccessor(index)->getName() == "bb_1002";
        }
      }
    }
    hasInternalBlock |= block.getName().starts_with("bb_1000") &&
                        block.getName() != "bb_1000";
  }

  return expect(entryBranchesToBlockEnd,
                "padding target did not fold to the native block successor") &&
         expect(hasInternalBlock,
                "padding target dropped the instruction-internal false edge") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after padding target lowering");
}

bool testNativeInternalConditionalJoinUsesPhiForPartialUniqueDef() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(relativeCbranchOp(0x1000, 2));
  program.Ops.push_back(copyFromUnknownUniqueOp(0x1000));
  program.Ops.push_back(copyUniqueToUniqueOp(0x1000, 0x400, 0x300));
  program.Ops.push_back(returnOp(0x1000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_internal_conditional_unique_join";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr,
              "internal conditional unique join function is missing")) {
    return false;
  }

  bool hasPhi = false;
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &inst : block) {
      hasPhi |= llvm::isa<llvm::PHINode>(&inst);
    }
  }

  return expect(hasPhi,
                "partial unique definition did not create a join PHI") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after partial unique join lowering");
}

bool testNativeInternalConditionalRequiresTrueSuccessorFact() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(cbranchOp(0x1000, 0x1001));
  program.Ops.push_back(copyFromUnknownUniqueOp(0x1000));
  program.Ops.push_back(returnOp(0x1001));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_internal_conditional_missing_true";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x1001, 0x1002);
  config.BlockSuccessors.emplace(0x1001, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "native internal conditional without true successor fact "
                "should fail") &&
         expect(errorMessage.find("missing successor facts") !=
                    std::string::npos,
                "missing internal conditional true successor facts error was "
                "not reported");
}

bool testNativeConditionalSuccessorsRejectMultipleFalseTargets() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(cbranchOp(0x1000, 0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_conditional_multiple_false";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2001);
  config.BlockRanges.emplace(0x3000, 0x3001);
  config.BlockRanges.emplace(0x4000, 0x4001);
  config.BlockSuccessors.emplace(
      0x1000, std::vector<uint64_t>{0x2000, 0x3000, 0x4000});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "native conditional with multiple false successors should "
                "fail") &&
         expect(errorMessage.find("multiple false successors") !=
                    std::string::npos,
                "multiple false successor error was not reported");
}

bool testNativeIndirectBranchCanUseSingleSuccessor() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(branchIndOp(0x1000));
  program.Ops.push_back(returnOp(0x2000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_indirect_single_successor";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2001);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{0x2000});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  if (!expect(function != nullptr,
              "native indirect branch function is missing")) {
    return false;
  }

  llvm::BasicBlock *sourceBlock = nullptr;
  for (llvm::BasicBlock &block : *function) {
    if (block.getName() == "bb_1000") {
      sourceBlock = &block;
      break;
    }
  }
  if (!expect(sourceBlock != nullptr,
              "native indirect branch source block is missing")) {
    return false;
  }
  auto *branch = llvm::dyn_cast<llvm::BranchInst>(sourceBlock->getTerminator());
  return expect(branch != nullptr && branch->isUnconditional(),
                "native indirect branch did not lower to a direct branch") &&
         expect(branch->getSuccessor(0)->getName() == "bb_2000",
                "native indirect branch ignored successor facts") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after indirect successor lowering");
}

bool testNativeIndirectBranchRequiresSuccessorFacts() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(branchIndOp(0x1000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_indirect_missing_successors";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  return expect(module == nullptr,
                "native indirect branch without successor facts should fail") &&
         expect(errorMessage.find("missing successor facts") !=
                    std::string::npos,
                "missing indirect successor facts error was not reported");
}

bool testNativeIndirectBranchWithNoSuccessorsIsUnknownTailCall() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(branchIndOp(0x1000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_indirect_no_successors";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;
  bool hasTailCall = false;
  bool hasReturn = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        if (auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction)) {
          hasTailCall |= call->isTailCall();
        }
        hasReturn |= llvm::isa<llvm::ReturnInst>(&instruction);
      }
    }
  }

  return expect(module != nullptr,
                "native indirect branch with empty successors should lower") &&
         expect(function != nullptr,
                "empty indirect successor function is missing") &&
         expect(hasTailCall,
                "empty indirect successor did not lower as tail call") &&
         expect(hasReturn,
                "empty indirect successor did not return after tail call") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after empty indirect successor");
}

bool testNativeIndirectBranchLowersMultipleSuccessorsAsSwitch() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Ops.push_back(branchIndOp(0x1000));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "native_indirect_multiple_successors";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockRanges.emplace(0x2000, 0x2001);
  config.BlockRanges.emplace(0x3000, 0x3001);
  config.BlockSuccessors.emplace(0x1000,
                                 std::vector<uint64_t>{0x2000, 0x3000});
  config.BlockSuccessors.emplace(0x2000, std::vector<uint64_t>{});
  config.BlockSuccessors.emplace(0x3000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function = module ? module->getFunction(
                                          "native_indirect_multiple_successors")
                                    : nullptr;
  llvm::SwitchInst *switchInst = nullptr;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      if (auto *candidate =
              llvm::dyn_cast<llvm::SwitchInst>(block.getTerminator())) {
        switchInst = candidate;
      }
    }
  }
  llvm::BasicBlock *defaultBlock =
      switchInst == nullptr ? nullptr : switchInst->getDefaultDest();
  bool defaultIsTrap = false;
  bool defaultIsUnreachable = false;
  if (defaultBlock != nullptr) {
    defaultIsUnreachable =
        llvm::isa<llvm::UnreachableInst>(defaultBlock->getTerminator());
    for (llvm::Instruction &instruction :
         defaultBlock->instructionsWithoutDebug()) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
      defaultIsTrap |= call != nullptr && call->getIntrinsicID() ==
                                             llvm::Intrinsic::trap;
    }
  }
  return expect(module != nullptr,
                "native indirect branch with multiple successors should lower") &&
         expect(function != nullptr,
                "multiple indirect successor function is missing") &&
         expect(switchInst != nullptr,
                "multiple indirect successor branch did not lower as switch") &&
         expect(defaultIsTrap,
                "multiple indirect switch default did not lower to trap") &&
         expect(defaultIsUnreachable,
                "multiple indirect switch default did not end unreachable") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after multiple indirect successor");
}

bool functionUsesGlobal(llvm::Function *function, const std::string &name) {
  if (function == nullptr) {
    return false;
  }
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
      for (llvm::Value *operand : instruction.operands()) {
        if (auto *global = llvm::dyn_cast<llvm::GlobalVariable>(operand)) {
          if (global->getName() == name) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

bool testX64CallSuppressesReturnAddressStackEffect() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Ops.push_back(rspSub8Op(0x1000, 5));
  program.Ops.push_back(storeReturnAddressOp(0x1000, 5));
  program.Ops.push_back(callOp(0x1000, 0x2000, 5));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x64_call_suppresses_return_address_stack";
  config.AddressResolver.addInternalFunction(0x2000, "callee");

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;
  llvm::Function *callee = module ? module->getFunction("callee") : nullptr;

  bool hasCall = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        hasCall |= call != nullptr && call->getCalledFunction() == callee;
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x64 call function is missing") &&
         expect(hasCall, "x64 call did not lower to callee call") &&
         expect(!functionUsesGlobal(function, "RSP"),
                "x64 call kept return-address RSP update") &&
         expect(!functionUsesGlobal(function, "notdec_ram"),
                "x64 call kept return-address stack store") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x64 call stack suppression");
}

bool testX64ReturnSuppressesReturnAddressStackEffect() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Ops.push_back(loadReturnTargetOp(0x1000, 1));
  program.Ops.push_back(rspAdd8Op(0x1000, 1));
  program.Ops.push_back(x64ReturnOp(0x1000, 1));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x64_return_suppresses_return_address_stack";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x64 return function is missing") &&
         expect(!functionUsesGlobal(function, "RSP"),
                "x64 return kept return-address RSP update") &&
         expect(!functionUsesGlobal(function, "RIP"),
                "x64 return kept return-address target load") &&
         expect(!functionUsesGlobal(function, "notdec_ram"),
                "x64 return kept return-address stack load") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x64 return stack suppression");
}

bool testNonX64DoesNotSuppressCallStackEffect() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Registers.push_back({"register", 0x20, 8, "RSP"});
  program.Ops.push_back(rspSub8Op(0x1000, 5));
  program.Ops.push_back(storeReturnAddressOp(0x1000, 5));
  program.Ops.push_back(callOp(0x1000, 0x2000, 5));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "non_x64_keeps_call_stack_effect";
  config.AddressResolver.addInternalFunction(0x2000, "callee");

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "non-x64 call function is missing") &&
         expect(functionUsesGlobal(function, "RSP"),
                "non-x64 call incorrectly removed RSP update") &&
         expect(functionUsesGlobal(function, "notdec_ram"),
                "non-x64 call incorrectly removed stack store") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after non-x64 call lowering");
}

bool testX86PcThunkCallFoldsToConstantBase() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Registers.push_back({"register", 0x20, 4, "ESP"});
  program.Registers.push_back({"register", 0x28, 4, "EIP"});
  program.Registers.push_back({"register", 0x30, 4, "EBX"});

  auto op = [&](uint64_t address, uint64_t instructionSize,
                notdec::bin2llvm::PcodeOpcode opcode,
                std::optional<notdec::bin2llvm::VarnodeView> output,
                std::vector<notdec::bin2llvm::VarnodeView> inputs) {
    notdec::bin2llvm::PcodeOpView view;
    view.Address = address;
    view.InstructionSize = instructionSize;
    view.Opcode = opcode;
    view.OpcodeName = notdec::bin2llvm::pcodeOpcodeName(opcode);
    view.Output = std::move(output);
    view.Inputs = std::move(inputs);
    return view;
  };

  // call 0x1740 (get_pc_thunk.bx) at 0x1000: return address 0x1005 is pushed,
  // then `add $0x547f, %ebx` folds to EBX = 0x1005 + 0x547f = 0x6584.
  program.Ops.push_back(op(0x1000, 5, notdec::bin2llvm::PcodeOpcode::IntSub,
                           registerVarnode(0x20, 4, "ESP"),
                           {registerVarnode(0x20, 4, "ESP"),
                            constVarnode(4, 4)}));
  program.Ops.push_back(op(0x1000, 5, notdec::bin2llvm::PcodeOpcode::Store,
                           std::nullopt,
                           {constVarnode(0, 4),
                            registerVarnode(0x20, 4, "ESP"),
                            constVarnode(0x1005, 4)}));
  program.Ops.push_back(op(0x1000, 5, notdec::bin2llvm::PcodeOpcode::Call,
                           std::nullopt, {ramVarnode(0x1740, 4)}));
  program.Ops.push_back(op(0x1005, 3, notdec::bin2llvm::PcodeOpcode::IntAdd,
                           registerVarnode(0x30, 4, "EBX"),
                           {registerVarnode(0x30, 4, "EBX"),
                            constVarnode(0x547f, 4)}));
  program.Ops.push_back(op(0x1008, 1, notdec::bin2llvm::PcodeOpcode::Return,
                           std::nullopt, {registerVarnode(0x28, 4, "EIP")}));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x86_pc_thunk_folds_to_constant";
  config.AddressResolver.addPcThunk(0x1740, "EBX");

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasCall = false;
  llvm::ConstantInt *ebxStore = nullptr;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        hasCall |= llvm::isa<llvm::CallBase>(&instruction);
        auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
        if (store == nullptr) {
          continue;
        }
        llvm::GlobalVariable *global =
            llvm::dyn_cast<llvm::GlobalVariable>(store->getPointerOperand());
        if (global != nullptr && global->getName() == "EBX") {
          ebxStore = llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
        }
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "thunk fold function is missing") &&
         expect(!hasCall, "thunk call was not folded away") &&
         expect(ebxStore != nullptr &&
                    ebxStore->getZExtValue() == 0x1005 + 0x547f,
                "thunk base register was not folded to fallthrough + imm") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after thunk fold");
}

bool testFunctionAddressConstantBecomesFunctionReference() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);

  notdec::bin2llvm::PcodeOpView store;
  store.Address = 0x1000;
  store.InstructionSize = 5;
  store.Opcode = notdec::bin2llvm::PcodeOpcode::Store;
  store.OpcodeName = "STORE";
  store.Inputs.push_back(constVarnode(0, 8));
  store.Inputs.push_back(constVarnode(0x3000, 8));
  store.Inputs.push_back(constVarnode(0x2000, 8));
  program.Ops.push_back(store);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "code_address_store";
  config.EntryAddress = 0x1000;
  config.AddressResolver.addInternalFunction(0x2000,
                                             "known_code_address_callee");

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  llvm::Function *callee = module->getFunction("known_code_address_callee");
  if (!expect(function != nullptr, "code address store function missing") ||
      !expect(callee != nullptr, "code address callee declaration missing")) {
    return false;
  }

  bool sawFunctionReference = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    llvm::Value *value = store->getValueOperand();
    if (auto *constant = llvm::dyn_cast<llvm::ConstantExpr>(value)) {
      if (constant->getOpcode() == llvm::Instruction::PtrToInt) {
        sawFunctionReference =
            constant->getOperand(0)->stripPointerCasts() == callee;
      }
    } else if (auto *cast = llvm::dyn_cast<llvm::PtrToIntInst>(value)) {
      sawFunctionReference =
          cast->getPointerOperand()->stripPointerCasts() == callee;
    }
  }

  return expect(sawFunctionReference,
                "pointer-sized code address did not become ptrtoint @function") &&
         expect(!callee->use_empty(),
                "materialized code address was not a function use") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after code address materialization");
}


bool isPtrToIntTo(llvm::Value *value, llvm::Value *expected) {
  if (auto *constant = llvm::dyn_cast<llvm::ConstantExpr>(value)) {
    return constant->getOpcode() == llvm::Instruction::PtrToInt &&
           constant->getOperand(0)->stripPointerCasts() == expected;
  }
  if (auto *cast = llvm::dyn_cast<llvm::PtrToIntInst>(value)) {
    return cast->getPointerOperand()->stripPointerCasts() == expected;
  }
  return false;
}

std::vector<llvm::Value *> storeValuesOf(llvm::Function *function) {
  std::vector<llvm::Value *> values;
  if (function == nullptr) {
    return values;
  }
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      values.push_back(store->getValueOperand());
    }
  }
  return values;
}

// `mov mem, imm`-shaped synthetic op: the third input is the constant
// under test, lowered through PcodeLowerer::read() with this op as
// CurrentOp, so Mnemonic/Body decide its ConstantAddressOrigin.
notdec::bin2llvm::PcodeOpView constStoreOp(uint64_t address, uint64_t value,
                                           const char *mnemonic,
                                           const char *body) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.InstructionSize = 7;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Store;
  op.OpcodeName = "STORE";
  op.Mnemonic = mnemonic;
  op.Body = body;
  op.Inputs.push_back(constVarnode(0, 8));
  op.Inputs.push_back(constVarnode(0x7000, 8));
  op.Inputs.push_back(constVarnode(value, 8));
  return op;
}

bool testPieRawImmediateConstantStaysScalar() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  // MOV EDX, 0x2000 in a PIE binary: a plain scalar (e.g. BUFSIZ),
  // even though 0x2000 is a registered internal function entry.
  program.Ops.push_back(constStoreOp(0x1000, 0x2000, "MOV", "EDX, 0x2000"));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "pie_raw_immediate_scalar";
  config.EntryAddress = 0x1000;
  config.AddressResolver.setBinaryKind(
      notdec::bin2llvm::NativeBinaryKind::PieOrShared);
  config.AddressResolver.addInternalFunction(0x2000, "internal_cb");

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  bool sawScalar = false;
  for (llvm::Value *value : storeValuesOf(function)) {
    auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value);
    sawScalar |= constant != nullptr && constant->getZExtValue() == 0x2000;
  }
  return expect(function != nullptr, "PIE raw immediate function missing") &&
         expect(sawScalar, "PIE raw immediate was not kept as ConstantInt") &&
         expect(module->getFunction("internal_cb") == nullptr,
                "PIE raw immediate materialized internal_cb as a function") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after PIE raw immediate test");
}

bool testPieLeaConstantSymbolizesInternalFunction() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Ops.push_back(
      constStoreOp(0x1000, 0x4ef0, "LEA", "RDI, [0x4ef0]"));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "pie_lea_internal";
  config.EntryAddress = 0x1000;
  config.AddressResolver.setBinaryKind(
      notdec::bin2llvm::NativeBinaryKind::PieOrShared);
  config.AddressResolver.addInternalFunction(0x4ef0, "internal_cb");

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  llvm::Function *callee = module->getFunction("internal_cb");
  bool sawPtrToInt = false;
  for (llvm::Value *value : storeValuesOf(function)) {
    sawPtrToInt |= callee != nullptr && isPtrToIntTo(value, callee);
  }
  return expect(function != nullptr, "PIE LEA internal function missing") &&
         expect(callee != nullptr, "PIE LEA internal callee missing") &&
         expect(sawPtrToInt, "PIE LEA constant did not become ptrtoint") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after PIE LEA internal test");
}

bool testPieLeaConstantSymbolizesPltStub() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Ops.push_back(
      constStoreOp(0x1000, 0x1050, "LEA", "RDI, [0x1050]"));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "pie_lea_plt";
  config.EntryAddress = 0x1000;
  config.AddressResolver.setBinaryKind(
      notdec::bin2llvm::NativeBinaryKind::PieOrShared);
  config.AddressResolver.addExternalPltStub(0x1050, "strcmp");

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  llvm::Function *callee = module->getFunction("strcmp");
  bool sawPtrToInt = false;
  for (llvm::Value *value : storeValuesOf(function)) {
    sawPtrToInt |= callee != nullptr && isPtrToIntTo(value, callee);
  }
  return expect(function != nullptr, "PIE LEA PLT function missing") &&
         expect(callee != nullptr, "PIE LEA PLT callee missing") &&
         expect(sawPtrToInt, "PIE LEA PLT constant did not become ptrtoint") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after PIE LEA PLT test");
}

bool testExecRawImmediateSymbolizesNonRuntimeFunctionOnly() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Ops.push_back(
      constStoreOp(0x1000, 0x401200, "MOV", "EDI, 0x401200"));
  program.Ops.push_back(
      constStoreOp(0x1007, 0x401000, "MOV", "EDI, 0x401000"));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "exec_raw_immediate";
  config.EntryAddress = 0x1000;
  config.AddressResolver.setBinaryKind(
      notdec::bin2llvm::NativeBinaryKind::Executable);
  config.AddressResolver.addInternalFunction(0x401200, "app_cb");
  config.AddressResolver.addInternalFunction(0x401000, "runtime_glue_fn",
                                             /*isRuntimeGlue=*/true);

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  llvm::Function *appCb = module->getFunction("app_cb");
  bool sawAppPtrToInt = false;
  bool sawRuntimeScalar = false;
  for (llvm::Value *value : storeValuesOf(function)) {
    sawAppPtrToInt |= appCb != nullptr && isPtrToIntTo(value, appCb);
    auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value);
    sawRuntimeScalar |=
        constant != nullptr && constant->getZExtValue() == 0x401000;
  }
  return expect(function != nullptr, "ET_EXEC raw immediate function missing") &&
         expect(appCb != nullptr, "ET_EXEC app_cb declaration missing") &&
         expect(sawAppPtrToInt,
                "ET_EXEC raw immediate did not symbolize app function") &&
         expect(sawRuntimeScalar,
                "ET_EXEC runtime glue constant was symbolized") &&
         expect(module->getFunction("runtime_glue_fn") == nullptr,
                "ET_EXEC runtime glue was materialized as a function") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after ET_EXEC raw immediate test");
}

bool testCopyAndGotExternalDataLowerToGlobals() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);

  auto copyOp = [](uint64_t address, notdec::bin2llvm::VarnodeView output,
                   notdec::bin2llvm::VarnodeView input) {
    notdec::bin2llvm::PcodeOpView op;
    op.Address = address;
    op.InstructionSize = 7;
    op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
    op.OpcodeName = "COPY";
    op.Mnemonic = "MOV";
    op.Output = std::move(output);
    op.Inputs.push_back(std::move(input));
    return op;
  };

  // ram[0x8020] = 0x1234 writes the COPY external object @stdout.
  program.Ops.push_back(
      copyOp(0x1000, ramVarnode(0x8020, 8), constVarnode(0x1234, 8)));
  // ram[0x9010] = ram[0x8020] loads @stdout contents.
  program.Ops.push_back(
      copyOp(0x1007, ramVarnode(0x9010, 8), ramVarnode(0x8020, 8)));
  // ram[0x9018] = ram[0x3fd0] materializes &@ext_var from its GOT slot.
  program.Ops.push_back(
      copyOp(0x100e, ramVarnode(0x9018, 8), ramVarnode(0x3fd0, 8)));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "external_data_slots";
  config.EntryAddress = 0x1000;
  config.AddressResolver.setBinaryKind(
      notdec::bin2llvm::NativeBinaryKind::Executable);
  config.AddressResolver.addCopyExternalDataSlot(0x8020, "stdout");
  config.AddressResolver.addGotExternalDataSlot(0x3fd0, "ext_var");

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  if (!expect(module != nullptr, errorMessage)) {
    return false;
  }
  llvm::Function *function = module->getFunction(config.EntryFunctionName);
  llvm::GlobalVariable *stdoutGlobal = module->getGlobalVariable("stdout");
  llvm::GlobalVariable *extVarGlobal = module->getGlobalVariable("ext_var");

  bool storedToStdout = false;
  bool loadedFromStdout = false;
  bool sawExtVarPtrToInt = false;
  if (function != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        storedToStdout |= stdoutGlobal != nullptr &&
                          store->getPointerOperand()->stripPointerCasts() ==
                              stdoutGlobal;
        sawExtVarPtrToInt |= extVarGlobal != nullptr &&
                             isPtrToIntTo(store->getValueOperand(),
                                          extVarGlobal);
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        loadedFromStdout |= stdoutGlobal != nullptr &&
                            load->getPointerOperand()->stripPointerCasts() ==
                                stdoutGlobal;
      }
    }
  }

  return expect(function != nullptr, "external data function missing") &&
         expect(stdoutGlobal != nullptr &&
                     stdoutGlobal->getLinkage() ==
                         llvm::GlobalValue::ExternalLinkage,
                 "COPY external @stdout global missing or not external") &&
         expect(extVarGlobal != nullptr &&
                     extVarGlobal->getLinkage() ==
                         llvm::GlobalValue::ExternalLinkage,
                 "GOT external @ext_var global missing or not external") &&
         expect(stdoutGlobal != nullptr && stdoutGlobal->isDeclaration(),
                "COPY external @stdout global is not an external declaration") &&
         expect(extVarGlobal != nullptr && extVarGlobal->isDeclaration(),
                "GOT external @ext_var global is not an external declaration") &&
         expect(storedToStdout, "COPY slot write did not store to @stdout") &&
         expect(loadedFromStdout, "COPY slot read did not load from @stdout") &&
         expect(sawExtVarPtrToInt,
                 "GOT data slot read did not become ptrtoint @ext_var") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                 "module failed verifier after external data test");
}

bool testFunctionPointerMetadataRoundTrip() {
  llvm::LLVMContext context;
  llvm::Module module("relocation-metadata", context);
  module.setDataLayout("e-p:64:64");

  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {}, false);
  llvm::Function *target = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, "slot_target", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", target);
  llvm::IRBuilder<> builder(entry);
  builder.CreateRet(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 1));

  std::vector<notdec::bin2llvm::NativeFunctionPointerSlot> slots = {
      {0x2000, 8, "slot_target", true}, {0x2008, 8, "missing_target"}};
  notdec::bin2llvm::attachNativeFunctionPointerMetadata(module, slots);
  auto parsed = notdec::bin2llvm::readNativeFunctionPointerMetadata(module);

  bool foundTarget = false;
  bool missingTargetIsNull = false;
  bool relroFlagPreserved = false;
  bool mutableFlagPreserved = false;
  for (const auto &slot : parsed) {
    if (slot.Address == 0x2000 && slot.Width == 8 &&
        slot.Target == target && slot.IsRelroImmutable) {
      relroFlagPreserved = true;
    }
    if (slot.Address == 0x2000 && slot.Width == 8 &&
        slot.Target == target) {
      foundTarget = true;
    }
    if (slot.Address == 0x2008) {
      missingTargetIsNull = slot.Target == nullptr;
      mutableFlagPreserved = !slot.IsRelroImmutable;
    }
  }
  // Written nodes must be 4-operand {address, width, name, relroFlag}.
  bool nodesAreFourOperand = false;
  if (llvm::NamedMDNode *named =
          module.getNamedMetadata("notdec.relocation.function_pointer")) {
    nodesAreFourOperand = named->getNumOperands() == 2;
    for (llvm::MDNode *node : named->operands()) {
      nodesAreFourOperand &= node != nullptr && node->getNumOperands() == 4;
    }
  }

  return expect(parsed.size() == 2, "metadata round-trip lost slots") &&
         expect(foundTarget, "metadata function target was not resolved") &&
         expect(missingTargetIsNull,
                 "missing metadata target was not reported as null") &&
         expect(nodesAreFourOperand,
                "function-pointer metadata nodes are not 4-operand") &&
         expect(relroFlagPreserved,
                "RELRO immutable flag did not round-trip as true") &&
         expect(mutableFlagPreserved,
                "mutable slot flag did not round-trip as false") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                 "module failed verifier after metadata attach");
}

bool testFunctionPointerSlotPromotesToDirectCall() {
  llvm::LLVMContext context;
  llvm::Module module("function-pointer-slot-promotion", context);
  module.setDataLayout("e-p:64:64");

  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getInt64Ty(context), {llvm::Type::getInt64Ty(context)},
      false);
  llvm::Function *target = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, "slot_target", module);
  llvm::BasicBlock *targetEntry =
      llvm::BasicBlock::Create(context, "entry", target);
  llvm::IRBuilder<> targetBuilder(targetEntry);
  targetBuilder.CreateRet(target->getArg(0));

  llvm::Function *caller = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "slot_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(callerEntry);
  llvm::Constant *slotAddress = llvm::ConstantExpr::getIntToPtr(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x2000),
      llvm::PointerType::get(context, 0));
  llvm::Value *loaded = builder.CreateLoad(
      llvm::Type::getInt64Ty(context), slotAddress);
  llvm::Value *callee = builder.CreateIntToPtr(
      loaded, llvm::PointerType::get(context, 0));
  builder.CreateCall(functionType, callee, {caller->getArg(0)});
  builder.CreateRet(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0));

  std::vector<notdec::bin2llvm::NativeFunctionPointerSlot> slots = {
      {0x2000, 8, "slot_target"}};
  notdec::bin2llvm::attachNativeFunctionPointerMetadata(module, slots);
  auto summary = notdec::bin2llvm::runNativeFunctionPointerPromotion(module);

  llvm::CallBase *rewrittenCall = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(caller)) {
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      rewrittenCall = call;
    }
  }

  return expect(summary.SlotsWithKnownSingleTarget == 1,
                "relocation slot was not recognized") &&
         expect(summary.IndirectCallsPromoted == 1,
                "indirect call was not promoted") &&
         expect(rewrittenCall != nullptr &&
                    rewrittenCall->getCalledFunction() == target,
                "call was not rewritten to the direct target") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after indirect call promotion");
}

bool testModifiedFunctionPointerSlotIsNotPromoted() {
  llvm::LLVMContext context;
  llvm::Module module("function-pointer-slot-writable", context);
  module.setDataLayout("e-p:64:64");

  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {}, false);
  llvm::Function *target = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, "slot_target", module);
  llvm::BasicBlock *targetEntry =
      llvm::BasicBlock::Create(context, "entry", target);
  llvm::IRBuilder<> targetBuilder(targetEntry);
  targetBuilder.CreateRet(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 1));

  llvm::Function *caller = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "slot_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(callerEntry);
  llvm::Constant *slotAddress = llvm::ConstantExpr::getIntToPtr(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x3000),
      llvm::PointerType::get(context, 0));
  llvm::Value *loaded = builder.CreateLoad(
      llvm::Type::getInt64Ty(context), slotAddress);
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x1234),
      slotAddress);
  llvm::Value *callee = builder.CreateIntToPtr(
      loaded, llvm::PointerType::get(context, 0));
  builder.CreateCall(functionType, callee);
  builder.CreateRet(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0));

  std::vector<notdec::bin2llvm::NativeFunctionPointerSlot> slots = {
      {0x3000, 8, "slot_target"}};
  notdec::bin2llvm::attachNativeFunctionPointerMetadata(module, slots);
  auto summary = notdec::bin2llvm::runNativeFunctionPointerPromotion(module);

  llvm::CallBase *rewrittenCall = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(caller)) {
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      rewrittenCall = call;
    }
  }

  return expect(summary.SlotsWithUnknownWrites == 1,
                "unknown write to relocation slot was not detected") &&
         expect(summary.IndirectCallsPromoted == 0,
                "call through modified slot was incorrectly promoted") &&
         expect(rewrittenCall != nullptr &&
                    rewrittenCall->getCalledFunction() == nullptr,
                "call through modified slot was rewritten") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after writable slot test");
}

bool testEscapedFunctionPointerSlotIsNotPromoted() {
  llvm::LLVMContext context;
  llvm::Module module("function-pointer-slot-escaped", context);
  module.setDataLayout("e-p:64:64");

  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {}, false);
  llvm::Function *target = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, "slot_target", module);
  llvm::BasicBlock *targetEntry =
      llvm::BasicBlock::Create(context, "entry", target);
  llvm::IRBuilder<> targetBuilder(targetEntry);
  targetBuilder.CreateRet(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 1));

  auto *registerType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {llvm::Type::getInt64Ty(context)},
      false);
  llvm::Function *escape = llvm::Function::Create(
      registerType, llvm::GlobalValue::ExternalLinkage, "escape_sink", module);

  llvm::Function *caller = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "slot_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(callerEntry);
  llvm::Constant *slotAddress = llvm::ConstantExpr::getIntToPtr(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x4000),
      llvm::PointerType::get(context, 0));
  llvm::Value *loaded = builder.CreateLoad(
      llvm::Type::getInt64Ty(context), slotAddress);
  // The slot address is passed as a plain integer: a callee could write it.
  builder.CreateCall(
      escape,
      {llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x4000)});
  llvm::Value *callee = builder.CreateIntToPtr(
      loaded, llvm::PointerType::get(context, 0));
  builder.CreateCall(functionType, callee);
  builder.CreateRet(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0));

  std::vector<notdec::bin2llvm::NativeFunctionPointerSlot> slots = {
      {0x4000, 8, "slot_target"}};
  notdec::bin2llvm::attachNativeFunctionPointerMetadata(module, slots);
  auto summary = notdec::bin2llvm::runNativeFunctionPointerPromotion(module);

  llvm::CallBase *rewrittenCall = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(caller)) {
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (call->getCalledFunction() != escape) {
        rewrittenCall = call;
      }
    }
  }

  return expect(summary.SlotsWithEscapedAddress == 1,
                "escaped slot address was not detected") &&
         expect(summary.IndirectCallsPromoted == 0,
                "call through escaped slot was incorrectly promoted") &&
         expect(rewrittenCall != nullptr &&
                    rewrittenCall->getCalledFunction() == nullptr,
                "call through escaped slot was rewritten") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after escaped slot test");
}

bool testRelroFunctionPointerSlotPromotesDespiteEscape() {
  llvm::LLVMContext context;
  llvm::Module module("function-pointer-slot-relro-escaped", context);
  module.setDataLayout("e-p:64:64");

  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {}, false);
  llvm::Function *target = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, "slot_target", module);
  llvm::BasicBlock *targetEntry =
      llvm::BasicBlock::Create(context, "entry", target);
  llvm::IRBuilder<> targetBuilder(targetEntry);
  targetBuilder.CreateRet(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 1));

  auto *registerType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {llvm::Type::getInt64Ty(context)},
      false);
  llvm::Function *escape = llvm::Function::Create(
      registerType, llvm::GlobalValue::ExternalLinkage, "escape_sink", module);

  llvm::Function *caller = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "slot_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(callerEntry);
  llvm::Constant *slotAddress = llvm::ConstantExpr::getIntToPtr(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x6000),
      llvm::PointerType::get(context, 0));
  llvm::Value *loaded = builder.CreateLoad(
      llvm::Type::getInt64Ty(context), slotAddress);
  // The slot address escapes as a plain integer, exactly as in
  // testEscapedFunctionPointerSlotIsNotPromoted; the RELRO flag is the
  // only difference, and it must allow promotion.
  builder.CreateCall(
      escape,
      {llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x6000)});
  llvm::Value *callee = builder.CreateIntToPtr(
      loaded, llvm::PointerType::get(context, 0));
  builder.CreateCall(functionType, callee);
  builder.CreateRet(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0));

  std::vector<notdec::bin2llvm::NativeFunctionPointerSlot> slots = {
      {0x6000, 8, "slot_target", true}};
  notdec::bin2llvm::attachNativeFunctionPointerMetadata(module, slots);
  auto summary = notdec::bin2llvm::runNativeFunctionPointerPromotion(module);

  llvm::CallBase *rewrittenCall = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(caller)) {
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (call->getCalledFunction() != escape) {
        rewrittenCall = call;
      }
    }
  }

  return expect(summary.SlotsWithKnownSingleTarget == 1,
                "RELRO slot was not recognized as known single target") &&
         expect(summary.SlotsWithEscapedAddress == 0,
                "RELRO escaped slot was counted as escaped address") &&
         expect(summary.IndirectCallsPromoted == 1,
                "call through RELRO slot was not promoted") &&
         expect(rewrittenCall != nullptr &&
                    rewrittenCall->getCalledFunction() == target,
                "call through RELRO slot was not rewritten to direct target") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after RELRO escaped slot test");
}

bool testDynamicStoreMarksFunctionPointerSlotUnknown() {
  llvm::LLVMContext context;
  llvm::Module module("function-pointer-slot-dynamic-write", context);
  module.setDataLayout("e-p:64:64");

  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getInt64Ty(context), {llvm::Type::getInt64Ty(context)},
      false);
  llvm::Function *target = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, "slot_target", module);
  llvm::BasicBlock *targetEntry =
      llvm::BasicBlock::Create(context, "entry", target);
  llvm::IRBuilder<> targetBuilder(targetEntry);
  targetBuilder.CreateRet(target->getArg(0));

  llvm::Function *caller = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "slot_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(callerEntry);
  llvm::Constant *slotAddress = llvm::ConstantExpr::getIntToPtr(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x5000),
      llvm::PointerType::get(context, 0));
  llvm::Value *loaded = builder.CreateLoad(
      llvm::Type::getInt64Ty(context), slotAddress);
  llvm::Value *index = builder.CreateAnd(
      caller->getArg(0),
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 8));
  llvm::Value *dynamicAddress = builder.CreateAdd(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x5000), index);
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0),
      builder.CreateIntToPtr(dynamicAddress,
                             llvm::PointerType::get(context, 0)));
  llvm::Value *callee = builder.CreateIntToPtr(
      loaded, llvm::PointerType::get(context, 0));
  builder.CreateCall(functionType, callee, {caller->getArg(0)});
  builder.CreateRet(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0));

  std::vector<notdec::bin2llvm::NativeFunctionPointerSlot> slots = {
      {0x5000, 8, "slot_target"}};
  notdec::bin2llvm::attachNativeFunctionPointerMetadata(module, slots);
  auto summary = notdec::bin2llvm::runNativeFunctionPointerPromotion(module);

  return expect(summary.SlotsWithUnknownWrites == 1,
                "dynamic store from a slot base was not detected") &&
         expect(summary.IndirectCallsPromoted == 0,
                "call through dynamically written slot was promoted") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after dynamic write test");
}


bool testPartialRegisterWriteUsesPartialWriteHelper() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Registers.push_back({"register", 0x0, 8, "RAX"});
  program.Registers.push_back({"register", 0x0, 4, "EAX"});
  program.Ops.push_back(copyToPartialRegisterOp(0x1000));
  program.Ops.push_back(returnOp(0x1001));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "partial_register_write_helper";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasPartialWrite = false;
  bool hasRaxLoad = false;
  bool hasRaxStore = false;
  llvm::GlobalVariable *rax =
      module ? module->getGlobalVariable("RAX") : nullptr;
  if (function != nullptr) {
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        llvm::Function *callee = call->getCalledFunction();
        hasPartialWrite |=
            callee != nullptr &&
            callee->getName() == "notdec.partial_write.i64.i32";
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        hasRaxLoad |= load->getPointerOperand()->stripPointerCasts() == rax;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
        hasRaxStore |= store->getPointerOperand()->stripPointerCasts() == rax;
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "partial register function is missing") &&
         expect(hasPartialWrite, "partial register write did not use helper") &&
         expect(!hasRaxLoad, "partial register write kept old-value load") &&
         expect(!hasRaxStore, "partial register write used full register store") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after partial register helper lowering");
}

bool testPartialRegisterReadUsesPartialReadHelper() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Registers.push_back({"register", 0x0, 8, "RAX"});
  program.Registers.push_back({"register", 0x0, 4, "EAX"});
  program.Ops.push_back(copyFromPartialRegisterOp(0x1000));
  program.Ops.push_back(returnOp(0x1001));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "partial_register_read_helper";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasPartialRead = false;
  bool hasRaxLoad = false;
  llvm::GlobalVariable *rax =
      module ? module->getGlobalVariable("RAX") : nullptr;
  if (function != nullptr) {
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        llvm::Function *callee = call->getCalledFunction();
        hasPartialRead |=
            callee != nullptr &&
            callee->getName() == "notdec.partial_read.i64.i32";
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        hasRaxLoad |= load->getPointerOperand()->stripPointerCasts() == rax;
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "partial register read function is missing") &&
         expect(hasPartialRead, "partial register read did not use helper") &&
         expect(!hasRaxLoad, "partial register read kept full register load") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after partial register read lowering");
}


notdec::bin2llvm::PcodeOpView x87StackCopyOp(uint64_t address,
                                             uint64_t instructionSize,
                                             uint64_t dstOffset,
                                             uint64_t srcOffset,
                                             const std::string &dstName,
                                             const std::string &srcName) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.InstructionSize = instructionSize;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  op.OpcodeName = "COPY";
  op.Output = registerVarnode(dstOffset, 10, dstName);
  op.Inputs.push_back(registerVarnode(srcOffset, 10, srcName));
  return op;
}

notdec::bin2llvm::PcodeOpView x87UniqueCopyOp(uint64_t address,
                                              uint64_t instructionSize,
                                              uint64_t uniqueOffset,
                                              uint64_t srcOffset,
                                              const std::string &srcName) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.InstructionSize = instructionSize;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  op.OpcodeName = "COPY";
  op.Output = uniqueVarnode(uniqueOffset, 10);
  op.Inputs.push_back(registerVarnode(srcOffset, 10, srcName));
  return op;
}

notdec::bin2llvm::PcodeOpView x87CopyFromUniqueOp(uint64_t address,
                                                  uint64_t instructionSize,
                                                  uint64_t dstOffset,
                                                  uint64_t uniqueOffset,
                                                  const std::string &dstName) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.InstructionSize = instructionSize;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  op.OpcodeName = "COPY";
  op.Output = registerVarnode(dstOffset, 10, dstName);
  op.Inputs.push_back(uniqueVarnode(uniqueOffset, 10));
  return op;
}

// fildl (%ram): rolling push prefix, load i32, ST0 = INT2FLOAT(load).
void addX87FildlOps(notdec::bin2llvm::PcodeProgram &program, uint64_t address) {
  program.Ops.push_back(x87UniqueCopyOp(address, 1, 0x27180, 0x1170, "ST7"));
  for (unsigned index = 7; index >= 1; --index) {
    uint64_t dst = 0x1100 + index * 0x10;
    uint64_t src = 0x1100 + (index - 1) * 0x10;
    program.Ops.push_back(x87StackCopyOp(
        address, 1, dst, src, "ST" + std::to_string(index),
        "ST" + std::to_string(index - 1)));
  }
  program.Ops.push_back(
      x87CopyFromUniqueOp(address, 1, 0x1100, 0x27180, "ST0"));

  notdec::bin2llvm::PcodeOpView load;
  load.Address = address;
  load.InstructionSize = 1;
  load.Opcode = notdec::bin2llvm::PcodeOpcode::Load;
  load.OpcodeName = "LOAD";
  load.Output = uniqueVarnode(0x5580, 4);
  load.Inputs.push_back(constVarnode(0, 8));
  load.Inputs.push_back(ramVarnode(0x4000, 4));
  program.Ops.push_back(load);

  notdec::bin2llvm::PcodeOpView cast;
  cast.Address = address;
  cast.InstructionSize = 1;
  cast.Opcode = notdec::bin2llvm::PcodeOpcode::FloatInt2Float;
  cast.OpcodeName = "INT2FLOAT";
  cast.Output = registerVarnode(0x1100, 10, "ST0");
  cast.Inputs.push_back(uniqueVarnode(0x5580, 4));
  program.Ops.push_back(cast);
}

// fstpl (%ram): ST0 -> double, STORE, rolling pop suffix.
void addX87FstpOps(notdec::bin2llvm::PcodeProgram &program, uint64_t address) {
  notdec::bin2llvm::PcodeOpView cast;
  cast.Address = address;
  cast.InstructionSize = 1;
  cast.Opcode = notdec::bin2llvm::PcodeOpcode::FloatFloat2Float;
  cast.OpcodeName = "FLOAT2FLOAT";
  cast.Output = uniqueVarnode(0x5600, 8);
  cast.Inputs.push_back(registerVarnode(0x1100, 10, "ST0"));
  program.Ops.push_back(cast);

  notdec::bin2llvm::PcodeOpView store;
  store.Address = address;
  store.InstructionSize = 1;
  store.Opcode = notdec::bin2llvm::PcodeOpcode::Store;
  store.OpcodeName = "STORE";
  store.Inputs.push_back(constVarnode(0, 8));
  store.Inputs.push_back(ramVarnode(0x5000, 4));
  store.Inputs.push_back(uniqueVarnode(0x5600, 8));
  program.Ops.push_back(store);

  for (unsigned index = 0; index < 7; ++index) {
    uint64_t dst = 0x1100 + index * 0x10;
    uint64_t src = 0x1100 + (index + 1) * 0x10;
    program.Ops.push_back(x87StackCopyOp(
        address, 1, dst, src, "ST" + std::to_string(index),
        "ST" + std::to_string(index + 1)));
  }
}

bool testX87FildlFoldsToWindowPush() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FildlOps(program, 0x1000);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fildl";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasPush = false;
  bool hasSIToFP = false;
  bool hasOldLibraryCall = false;
  bool hasWindowShiftMetadata = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
          hasWindowShiftMetadata |=
              load->getMetadata("notdec.x87.window.shift") != nullptr;
        }
        hasSIToFP |= llvm::isa<llvm::SIToFPInst>(&instruction);
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          continue;
        }
        hasPush |= callee->getName() == "notdec.x87.push";
        hasOldLibraryCall |= callee->getName().starts_with("notdec.x87.") &&
                             callee->getName() != "notdec.x87.push";
      }
    }
  }

  // 入口 x87 栈为空：第一次 push 在 depth 0，ST1 是空槽，不读也不 spill。
  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fildl function is missing") &&
         expect(!hasPush,
                "a depth-0 x87 fildl must not spill into the x87 library") &&
         expect(hasSIToFP,
                "x87 fildl did not convert the i32 load to x86_fp80") &&
         expect(!hasWindowShiftMetadata,
                "a depth-0 x87 fildl must not read an empty window slot") &&
         expect(!hasOldLibraryCall,
                "x87 fildl still emitted a notdec.x87.fild.* library call") &&
         expect(functionUsesGlobal(function, "ST0"),
                "x87 fildl did not write the ST0 window") &&
         expect(!functionUsesGlobal(function, "ST1"),
                "a depth-0 x87 fildl must leave ST1 empty") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fildl window push");
}

bool testX87FstpFoldsToWindowPopStore() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FstpOps(program, 0x1000);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fstp";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasPop = false;
  bool hasStore = false;
  bool hasOldLibraryCall = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        hasStore |= llvm::isa<llvm::StoreInst>(&instruction);
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          continue;
        }
        hasPop |= callee->getName() == "notdec.x87.pop";
        hasOldLibraryCall |= callee->getName().starts_with("notdec.x87.") &&
                             callee->getName() != "notdec.x87.pop";
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fstp function is missing") &&
         expect(hasStore, "x87 fstp did not keep the result store") &&
         expect(hasPop,
                "x87 fstp did not emit notdec.x87.pop for the ST2 shift") &&
         expect(!hasOldLibraryCall,
                "x87 fstp still emitted a notdec.x87.fstp.* library call") &&
         expect(functionUsesGlobal(function, "ST0"),
                "x87 fstp did not read the ST0 window") &&
         expect(functionUsesGlobal(function, "ST1"),
                "x87 fstp did not shift ST1 into the ST0 window") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fstp window pop");
}

// fldz: INT2FLOAT(const) -> unique, rolling push, ST0 = COPY(unique).
// Mnemonic-driven classification must fold it to notdec.x87.fldz instead of
// matching the rolling push as a register operand.
void addX87FldzOps(notdec::bin2llvm::PcodeProgram &program, uint64_t address,
                   uint64_t uniqueOffset = 0x72900) {
  notdec::bin2llvm::PcodeOpView convert;
  convert.Address = address;
  convert.InstructionSize = 1;
  convert.Mnemonic = "FLDZ";
  convert.Opcode = notdec::bin2llvm::PcodeOpcode::FloatInt2Float;
  convert.OpcodeName = "INT2FLOAT";
  convert.Output = uniqueVarnode(uniqueOffset, 10);
  convert.Inputs.push_back(constVarnode(0, 4));
  program.Ops.push_back(convert);

  for (unsigned index = 7; index >= 1; --index) {
    notdec::bin2llvm::PcodeOpView op = x87StackCopyOp(
        address, 1, 0x1100 + index * 0x10, 0x1100 + (index - 1) * 0x10,
        "ST" + std::to_string(index), "ST" + std::to_string(index - 1));
    op.Mnemonic = "FLDZ";
    program.Ops.push_back(op);
  }

  notdec::bin2llvm::PcodeOpView write = x87CopyFromUniqueOp(
      address, 1, 0x1100, uniqueOffset, "ST0");
  write.Mnemonic = "FLDZ";
  program.Ops.push_back(write);
}

bool testX87FldzFoldsToWindowPushConstant() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FldzOps(program, 0x1000);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fldz";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasPush = false;
  bool hasOldLibraryCall = false;
  llvm::StoreInst *st0Store = nullptr;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
          if (auto *global =
                  llvm::dyn_cast<llvm::GlobalVariable>(store->getPointerOperand())) {
            if (global->getName() == "ST0") {
              st0Store = store;
            }
          }
        }
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          continue;
        }
        hasPush |= callee->getName() == "notdec.x87.push";
        hasOldLibraryCall |= callee->getName().starts_with("notdec.x87.") &&
                             callee->getName() != "notdec.x87.push";
      }
    }
  }

  bool st0StoreConstant = st0Store != nullptr &&
                          llvm::isa<llvm::Constant>(st0Store->getValueOperand());

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fldz function is missing") &&
         expect(!hasPush,
                "a depth-0 x87 fldz must not spill into the x87 library") &&
         expect(!hasOldLibraryCall,
                "x87 fldz still emitted a notdec.x87.fldz library call") &&
         expect(st0StoreConstant,
                "x87 fldz did not push a constant into the ST0 window") &&
         expect(!functionUsesGlobal(function, "ST1"),
                "a depth-0 x87 fldz must leave ST1 empty") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fldz window push");
}

// 入口 x87 栈为空：浅栈（depth 从不 >=2）的 push/pop 不需要经过 x87 库。
bool testX87ShallowWindowHasNoLibraryTraffic() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FldzOps(program, 0x1000);
  addX87FstpOps(program, 0x1001);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_shallow";
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  unsigned libraryCalls = 0;
  bool hasStore = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        hasStore |= llvm::isa<llvm::StoreInst>(&instruction);
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr && callee->getName().starts_with("notdec.x87.")) {
          ++libraryCalls;
        }
      }
    }
  }
  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 shallow function is missing") &&
         expect(hasStore, "x87 shallow fstp did not keep its store") &&
         expect(libraryCalls == 0,
                "a depth-0/1 x87 window must not touch the x87 library") &&
         expect(functionUsesGlobal(function, "ST0"),
                "x87 shallow window did not use ST0") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after shallow x87 window");
}

// 第三次 push 才把旧 ST1 挤出窗口（经过库），随之的 pop 也要从库里取回。
bool testX87DeepWindowSpillsToLibrary() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FldzOps(program, 0x1000, 0x72900);
  addX87FldzOps(program, 0x1001, 0x72920);
  addX87FldzOps(program, 0x1002, 0x72940);
  addX87FstpOps(program, 0x1003);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_deep";
  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  unsigned pushes = 0;
  unsigned pops = 0;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          continue;
        }
        pushes += callee->getName() == "notdec.x87.push" ? 1 : 0;
        pops += callee->getName() == "notdec.x87.pop" ? 1 : 0;
      }
    }
  }
  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 deep function is missing") &&
         expect(pushes == 1,
                "only the third x87 push should spill into the library") &&
         expect(pops == 1,
                "the x87 pop at depth 3 should refill from the library") &&
         expect(functionUsesGlobal(function, "ST1"),
                "the x87 deep window did not shift ST0 into ST1") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after deep x87 window");
}

// fdivrp %st,%st(2): ST2 = FLOAT_DIV(ST2, ST0) + rolling pop.  Ghidra names
// this FDIVP, so the mnemonic dispatch must recover the reverse name from the
// p-code operand order and pass the slot index as the intrinsic argument.
void addX87FdivrpSt2Ops(notdec::bin2llvm::PcodeProgram &program,
                        uint64_t address) {
  notdec::bin2llvm::PcodeOpView divide;
  divide.Address = address;
  divide.InstructionSize = 1;
  divide.Mnemonic = "FDIVP";
  divide.Opcode = notdec::bin2llvm::PcodeOpcode::FloatDiv;
  divide.OpcodeName = "FLOAT_DIV";
  divide.Output = registerVarnode(0x1120, 10, "ST2");
  divide.Inputs.push_back(registerVarnode(0x1120, 10, "ST2"));
  divide.Inputs.push_back(registerVarnode(0x1100, 10, "ST0"));
  program.Ops.push_back(divide);

  for (unsigned index = 0; index < 7; ++index) {
    notdec::bin2llvm::PcodeOpView op = x87StackCopyOp(
        address, 1, 0x1100 + index * 0x10, 0x1100 + (index + 1) * 0x10,
        "ST" + std::to_string(index), "ST" + std::to_string(index + 1));
    op.Mnemonic = "FDIVP";
    program.Ops.push_back(op);
  }
}

bool testX87FdivrpSt2FoldsToWindowPeekPoke() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FdivrpSt2Ops(program, 0x1000);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fdivrp_st2";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasPeek2 = false;
  bool hasPoke2 = false;
  bool hasPop = false;
  bool hasFDiv = false;
  bool hasOldLibraryCall = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        hasFDiv |= llvm::isa<llvm::BinaryOperator>(&instruction) &&
                   instruction.getOpcode() == llvm::Instruction::FDiv;
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          continue;
        }
        if (callee->getName() == "notdec.x87.peek" && call->arg_size() == 1) {
          if (auto *constant =
                  llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0))) {
            hasPeek2 |= constant->getZExtValue() == 2;
          }
        }
        if (callee->getName() == "notdec.x87.poke" && call->arg_size() == 2) {
          if (auto *constant =
                  llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0))) {
            hasPoke2 |= constant->getZExtValue() == 2;
          }
        }
        hasPop |= callee->getName() == "notdec.x87.pop";
        hasOldLibraryCall |= callee->getName() == "notdec.x87.fdivrp.sti";
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fdivrp st(2) function is missing") &&
         expect(hasPeek2,
                "x87 fdivrp st(2) did not peek slot 2 from the library") &&
         expect(hasPoke2,
                "x87 fdivrp st(2) did not poke slot 2 in the library") &&
         expect(hasPop,
                "x87 fdivrp st(2) did not pop after the operation") &&
         expect(hasFDiv, "x87 fdivrp st(2) did not emit an x86_fp80 fdiv") &&
         expect(!hasOldLibraryCall,
                "x87 fdivrp st(2) still emitted notdec.x87.fdivrp.sti") &&
         expect(functionUsesGlobal(function, "ST0"),
                "x87 fdivrp st(2) did not use the ST0 window") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fdivrp st(2) window pop");
}

// fsubr %st(0),%st(3): ST0 = st(3) - ST0, the reverse register form.  The
// p-code is FLOAT_SUB(st(3), ST0); the intrinsic name must keep the reverse
// direction (fsubr, not fsub).
void addX87FsubrSt3Ops(notdec::bin2llvm::PcodeProgram &program,
                       uint64_t address) {
  notdec::bin2llvm::PcodeOpView sub;
  sub.Opcode = notdec::bin2llvm::PcodeOpcode::FloatSub;
  sub.OpcodeName = "FLOAT_SUB";
  sub.Output = registerVarnode(0x1100, 10, "ST0");
  sub.Inputs.push_back(registerVarnode(0x1130, 10, "ST3"));
  sub.Inputs.push_back(registerVarnode(0x1100, 10, "ST0"));
  sub.Address = address;
  sub.InstructionSize = 1;
  sub.Mnemonic = "FSUBR";
  sub.Body = "ST0,ST3";
  program.Ops.push_back(sub);
}

bool testX87FsubrSt3FoldsToWindowPeek() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FsubrSt3Ops(program, 0x1000);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fsubr_st3";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasPeek3 = false;
  bool hasFSub = false;
  bool hasPop = false;
  bool hasOldLibraryCall = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        hasFSub |= llvm::isa<llvm::BinaryOperator>(&instruction) &&
                   instruction.getOpcode() == llvm::Instruction::FSub;
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          continue;
        }
        if (callee->getName() == "notdec.x87.peek" && call->arg_size() == 1) {
          if (auto *constant =
                  llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0))) {
            hasPeek3 |= constant->getZExtValue() == 3;
          }
        }
        hasPop |= callee->getName() == "notdec.x87.pop";
        hasOldLibraryCall |= callee->getName() == "notdec.x87.fsubr.sti";
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fsubr st(3) function is missing") &&
         expect(hasPeek3,
                "x87 fsubr st(3) did not peek slot 3 from the library") &&
         expect(hasFSub, "x87 fsubr st(3) did not emit an x86_fp80 fsub") &&
         expect(!hasPop, "x87 fsubr st(3) must not pop (no fsubrp)") &&
         expect(!hasOldLibraryCall,
                "x87 fsubr st(3) still emitted notdec.x87.fsubr.sti") &&
         expect(functionUsesGlobal(function, "ST0"),
                "x87 fsubr st(3) did not write the ST0 window") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fsubr st(3) window arith");
}

// fcomi/fucomip: compare ST0 with st(1), write EFLAGS/FPU status from the
// packed intrinsic result.  pop selects the FCOMIP/FUCOMIP rolling pop.
void addX87FcomiOps(notdec::bin2llvm::PcodeProgram &program, uint64_t address,
                    const std::string &mnemonic, bool pop) {
  auto push = [&](notdec::bin2llvm::PcodeOpView op) {
    op.Address = address;
    op.InstructionSize = 1;
    op.Mnemonic = mnemonic;
    program.Ops.push_back(op);
  };

  notdec::bin2llvm::PcodeOpView nan0;
  nan0.Opcode = notdec::bin2llvm::PcodeOpcode::FloatNan;
  nan0.OpcodeName = "FLOAT_NAN";
  nan0.Output = uniqueVarnode(0x2d300, 1);
  nan0.Inputs.push_back(registerVarnode(0x1100, 10, "ST0"));
  push(nan0);

  notdec::bin2llvm::PcodeOpView nan1;
  nan1.Opcode = notdec::bin2llvm::PcodeOpcode::FloatNan;
  nan1.OpcodeName = "FLOAT_NAN";
  nan1.Output = uniqueVarnode(0x2d380, 1);
  nan1.Inputs.push_back(registerVarnode(0x1110, 10, "ST1"));
  push(nan1);

  notdec::bin2llvm::PcodeOpView pf;
  pf.Opcode = notdec::bin2llvm::PcodeOpcode::BoolOr;
  pf.OpcodeName = "BOOL_OR";
  pf.Output = registerVarnode(0x202, 1, "PF");
  pf.Inputs.push_back(*nan0.Output);
  pf.Inputs.push_back(*nan1.Output);
  push(pf);

  notdec::bin2llvm::PcodeOpView equal;
  equal.Opcode = notdec::bin2llvm::PcodeOpcode::FloatEqual;
  equal.OpcodeName = "FLOAT_EQUAL";
  equal.Output = uniqueVarnode(0x2d480, 1);
  equal.Inputs.push_back(registerVarnode(0x1100, 10, "ST0"));
  equal.Inputs.push_back(registerVarnode(0x1110, 10, "ST1"));
  push(equal);

  notdec::bin2llvm::PcodeOpView zf;
  zf.Opcode = notdec::bin2llvm::PcodeOpcode::IntOr;
  zf.OpcodeName = "INT_OR";
  zf.Output = registerVarnode(0x206, 1, "ZF");
  zf.Inputs.push_back(*pf.Output);
  zf.Inputs.push_back(*equal.Output);
  push(zf);

  notdec::bin2llvm::PcodeOpView less;
  less.Opcode = notdec::bin2llvm::PcodeOpcode::FloatLess;
  less.OpcodeName = "FLOAT_LESS";
  less.Output = uniqueVarnode(0x2d580, 1);
  less.Inputs.push_back(registerVarnode(0x1100, 10, "ST0"));
  less.Inputs.push_back(registerVarnode(0x1110, 10, "ST1"));
  push(less);

  notdec::bin2llvm::PcodeOpView cf;
  cf.Opcode = notdec::bin2llvm::PcodeOpcode::IntOr;
  cf.OpcodeName = "INT_OR";
  cf.Output = registerVarnode(0x200, 1, "CF");
  cf.Inputs.push_back(*pf.Output);
  cf.Inputs.push_back(*less.Output);
  push(cf);

  auto clearReg = [&](uint64_t offset, uint32_t size,
                      const std::string &name) {
    notdec::bin2llvm::PcodeOpView op;
    op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
    op.OpcodeName = "COPY";
    op.Output = registerVarnode(offset, size, name);
    op.Inputs.push_back(constVarnode(0, size));
    push(op);
  };
  clearReg(0x20b, 1, "OF");
  clearReg(0x204, 1, "AF");
  clearReg(0x207, 1, "SF");
  clearReg(0x1091, 1, "C1");

  notdec::bin2llvm::PcodeOpView fsw;
  fsw.Opcode = notdec::bin2llvm::PcodeOpcode::IntAnd;
  fsw.OpcodeName = "INT_AND";
  fsw.Output = registerVarnode(0x10a2, 2, "FSW");
  fsw.Inputs.push_back(registerVarnode(0x10a2, 2, "FSW"));
  fsw.Inputs.push_back(constVarnode(0xfdff, 2));
  push(fsw);

  if (pop) {
    for (unsigned index = 0; index < 7; ++index) {
      notdec::bin2llvm::PcodeOpView op = x87StackCopyOp(
          address, 1, 0x1100 + index * 0x10, 0x1100 + (index + 1) * 0x10,
          "ST" + std::to_string(index), "ST" + std::to_string(index + 1));
      op.Mnemonic = mnemonic;
      program.Ops.push_back(op);
    }
  }
}

// fprem + fnstsw %ax + test $0x4,%ah + jne: the fmod retry loop found in
// libicu/libav/libpython.  Mirrors the real p-code: FPREM is a single-shot
// remainder (FLOAT_DIV/FLOAT_MULT/FLOAT_SUB), FNSTSW copies the status word
// to AX, TEST reads AH, and the branch loops back while C2 is set.
void addX87FpremFnstswOps(notdec::bin2llvm::PcodeProgram &program,
                          uint64_t address) {
  auto push = [&](notdec::bin2llvm::PcodeOpView op, uint64_t addr,
                  const std::string &mnemonic) {
    op.Address = addr;
    op.InstructionSize = 1;
    op.Mnemonic = mnemonic;
    program.Ops.push_back(op);
  };

  notdec::bin2llvm::PcodeOpView div;
  div.Opcode = notdec::bin2llvm::PcodeOpcode::FloatDiv;
  div.OpcodeName = "FLOAT_DIV";
  div.Output = uniqueVarnode(0xeec00, 10);
  div.Inputs.push_back(registerVarnode(0x1100, 10, "ST0"));
  div.Inputs.push_back(registerVarnode(0x1110, 10, "ST1"));
  push(div, address, "FPREM");

  notdec::bin2llvm::PcodeOpView mul;
  mul.Opcode = notdec::bin2llvm::PcodeOpcode::FloatMult;
  mul.OpcodeName = "FLOAT_MULT";
  mul.Output = uniqueVarnode(0xeec00, 10);
  mul.Inputs.push_back(uniqueVarnode(0xeec00, 10));
  mul.Inputs.push_back(registerVarnode(0x1110, 10, "ST1"));
  push(mul, address, "FPREM");

  notdec::bin2llvm::PcodeOpView rem;
  rem.Opcode = notdec::bin2llvm::PcodeOpcode::FloatSub;
  rem.OpcodeName = "FLOAT_SUB";
  rem.Output = registerVarnode(0x1100, 10, "ST0");
  rem.Inputs.push_back(registerVarnode(0x1100, 10, "ST0"));
  rem.Inputs.push_back(uniqueVarnode(0xeec00, 10));
  push(rem, address, "FPREM");

  notdec::bin2llvm::PcodeOpView copy;
  copy.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  copy.OpcodeName = "COPY";
  copy.Output = registerVarnode(0x0, 2, "AX");
  copy.Inputs.push_back(registerVarnode(0x10a2, 2, "FSW"));
  copy.Body = "AX";
  push(copy, address + 1, "FNSTSW");

  notdec::bin2llvm::PcodeOpView andOp;
  andOp.Opcode = notdec::bin2llvm::PcodeOpcode::IntAnd;
  andOp.OpcodeName = "INT_AND";
  andOp.Output = uniqueVarnode(0xdf700, 1);
  andOp.Inputs.push_back(registerVarnode(0x1, 1, "AH"));
  andOp.Inputs.push_back(constVarnode(0x4, 1));
  push(andOp, address + 2, "TEST");

  notdec::bin2llvm::PcodeOpView zf;
  zf.Opcode = notdec::bin2llvm::PcodeOpcode::IntEqual;
  zf.OpcodeName = "INT_EQUAL";
  zf.Output = registerVarnode(0x206, 1, "ZF");
  zf.Inputs.push_back(uniqueVarnode(0xdf700, 1));
  zf.Inputs.push_back(constVarnode(0, 1));
  push(zf, address + 2, "TEST");

  notdec::bin2llvm::PcodeOpView neg;
  neg.Opcode = notdec::bin2llvm::PcodeOpcode::BoolNegate;
  neg.OpcodeName = "BOOL_NEGATE";
  neg.Output = uniqueVarnode(0x24f00, 1);
  neg.Inputs.push_back(registerVarnode(0x206, 1, "ZF"));
  push(neg, address + 3, "JNE");

  notdec::bin2llvm::PcodeOpView cbranch;
  cbranch.Opcode = notdec::bin2llvm::PcodeOpcode::CBranch;
  cbranch.OpcodeName = "CBRANCH";
  notdec::bin2llvm::VarnodeView target;
  target.Space = "ram";
  target.Offset = address;
  target.Size = 8;
  cbranch.Inputs.push_back(std::move(target));
  cbranch.Inputs.push_back(uniqueVarnode(0x24f00, 1));
  push(cbranch, address + 3, "JNE");
}

bool testX87FcomiFoldsToDirectCompare() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Registers.push_back({"register", 0x200, 1, "CF"});
  program.Registers.push_back({"register", 0x202, 1, "PF"});
  program.Registers.push_back({"register", 0x206, 1, "ZF"});
  addX87FcomiOps(program, 0x1000, "FCOMI", false);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fcomi";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  unsigned fcmpCount = 0;
  bool hasX87LibraryCall = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        fcmpCount += llvm::isa<llvm::FCmpInst>(&instruction) ? 1 : 0;
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr &&
            callee->getName().starts_with("notdec.x87.")) {
          hasX87LibraryCall = true;
        }
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fcomi function is missing") &&
         expect(!hasX87LibraryCall,
                "x87 fcomi still emitted a notdec.x87.fcomi.* call") &&
         expect(fcmpCount >= 3,
                "x87 fcomi did not emit fcmp for PF/ZF/CF") &&
         expect(functionUsesGlobal(function, "CF"),
                "x87 fcomi did not write the CF flag") &&
         expect(functionUsesGlobal(function, "PF"),
                "x87 fcomi did not write the PF flag") &&
         expect(functionUsesGlobal(function, "ZF"),
                "x87 fcomi did not write the ZF flag") &&
         expect(functionUsesGlobal(function, "ST0"),
                "x87 fcomi did not read the ST0 window") &&
         expect(!functionUsesGlobal(function, "FPUStatusWord"),
                "x87 fcomi kept an FPUStatusWord global; the status word is "
                "library-internal") &&
         expect(!functionUsesGlobal(function, "C1"),
                "x87 fcomi kept a C1 global; the status word is "
                "library-internal") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fcomi window compare");
}

bool testX87FucomipFoldsToDirectCompareWithPop() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Registers.push_back({"register", 0x200, 1, "CF"});
  program.Registers.push_back({"register", 0x202, 1, "PF"});
  program.Registers.push_back({"register", 0x206, 1, "ZF"});
  addX87FcomiOps(program, 0x1000, "FUCOMIP", true);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fucomip";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasPop = false;
  bool hasX87LibraryCall = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          continue;
        }
        hasPop |= callee->getName() == "notdec.x87.pop";
        hasX87LibraryCall |=
            callee->getName() == "notdec.x87.fucomip.sti";
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fucomip function is missing") &&
         expect(!hasX87LibraryCall,
                "x87 fucomip still emitted a notdec.x87.fucomip.sti call") &&
         expect(hasPop,
                "x87 fucomip did not pop after the comparison") &&
         expect(functionUsesGlobal(function, "CF"),
                "x87 fucomip did not write the CF flag") &&
         expect(functionUsesGlobal(function, "ST0"),
                "x87 fucomip did not read the ST0 window") &&
         expect(!functionUsesGlobal(function, "FPUStatusWord"),
                "x87 fucomip kept an FPUStatusWord global; the status word is "
                "library-internal") &&
         expect(!functionUsesGlobal(function, "C1"),
                "x87 fucomip kept a C1 global; the status word is "
                "library-internal") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fucomip window compare");
}

bool testX87FpremFnstswFoldsToIntrinsicCalls() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Registers.push_back({"register", 0x0, 2, "AX"});
  program.Registers.push_back({"register", 0x206, 1, "ZF"});
  addX87FpremFnstswOps(program, 0x1000);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fprem_fnstsw";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasFprem = false;
  bool fpremSignatureOk = false;
  bool hasFnstsw = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          continue;
        }
        if (callee->getName() == "notdec.x87.fprem") {
          hasFprem = true;
          fpremSignatureOk = call->arg_size() == 2 &&
                             call->getType()->isX86_FP80Ty() &&
                             call->getArgOperand(0)->getType()->isX86_FP80Ty() &&
                             call->getArgOperand(1)->getType()->isX86_FP80Ty();
        }
        if (callee->getName() == "notdec.x87.fnstsw") {
          hasFnstsw = true;
        }
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fprem/fnstsw function is missing") &&
         expect(hasFprem, "x87 fprem did not fold to notdec.x87.fprem") &&
         expect(fpremSignatureOk,
                "x87 fprem must take/return x86_fp80 (ST0, ST1) -> ST0") &&
         expect(hasFnstsw, "x87 fnstsw did not fold to notdec.x87.fnstsw") &&
         expect(functionUsesGlobal(function, "AX"),
                "x87 fnstsw did not write the AX register") &&
         expect(functionUsesGlobal(function, "ST0"),
                "x87 fprem did not write its result into the ST0 window") &&
         expect(!functionUsesGlobal(function, "FPUStatusWord"),
                "x87 fnstsw read the FPUStatusWord global") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fprem/fnstsw folding");
}

// python fegetround/fesetround style sequence: fnstcw [mem] then fldcw [mem].
// Mirrors the real p-code: FNSTCW is COPY(FPUControlWord) -> STORE and FLDCW
// is LOAD -> COPY(FPUControlWord).  The mnemonic drives the classification;
// only the memory operand value comes from the p-code.
void addX87FnstcwFldcwOps(notdec::bin2llvm::PcodeProgram &program,
                          uint64_t address) {
  auto push = [&](notdec::bin2llvm::PcodeOpView op, uint64_t addr,
                  const std::string &mnemonic) {
    op.Address = addr;
    op.InstructionSize = 1;
    op.Mnemonic = mnemonic;
    program.Ops.push_back(op);
  };

  notdec::bin2llvm::PcodeOpView copyCw;
  copyCw.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  copyCw.OpcodeName = "COPY";
  copyCw.Output = uniqueVarnode(0x6a00, 2);
  copyCw.Inputs.push_back(registerVarnode(0x10a0, 2, "FPUControlWord"));
  copyCw.Body = "word ptr [RBP + -0x2]";
  push(copyCw, address, "FNSTCW");

  notdec::bin2llvm::PcodeOpView storeCw;
  storeCw.Opcode = notdec::bin2llvm::PcodeOpcode::Store;
  storeCw.OpcodeName = "STORE";
  storeCw.Inputs.push_back(constVarnode(0x558a4c827b20, 8));
  storeCw.Inputs.push_back(ramVarnode(0x1234, 8));
  storeCw.Inputs.push_back(uniqueVarnode(0x6a00, 2));
  storeCw.Body = "word ptr [RBP + -0x2]";
  push(storeCw, address, "FNSTCW");

  notdec::bin2llvm::PcodeOpView loadCw;
  loadCw.Opcode = notdec::bin2llvm::PcodeOpcode::Load;
  loadCw.OpcodeName = "LOAD";
  loadCw.Output = uniqueVarnode(0x6a01, 2);
  loadCw.Inputs.push_back(constVarnode(0x558a4c827b20, 8));
  loadCw.Inputs.push_back(ramVarnode(0x1238, 8));
  loadCw.Body = "word ptr [RBP + -0x4]";
  push(loadCw, address + 1, "FLDCW");

  notdec::bin2llvm::PcodeOpView writeCw;
  writeCw.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  writeCw.OpcodeName = "COPY";
  writeCw.Output = registerVarnode(0x10a0, 2, "FPUControlWord");
  writeCw.Inputs.push_back(uniqueVarnode(0x6a01, 2));
  writeCw.Body = "word ptr [RBP + -0x4]";
  push(writeCw, address + 1, "FLDCW");
}

bool testX87FnstcwFldcwFoldsToIntrinsicCalls() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Registers.push_back({"register", 0x10a0, 2, "FPUControlWord"});
  addX87FnstcwFldcwOps(program, 0x1000);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fnstcw_fldcw";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasFnstcw = false;
  bool hasFldcw = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr || call->getCalledFunction() == nullptr) {
          continue;
        }
        if (call->getCalledFunction()->getName() == "notdec.x87.fnstcw") {
          hasFnstcw = true;
        }
        if (call->getCalledFunction()->getName() == "notdec.x87.fldcw") {
          hasFldcw = true;
        }
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fnstcw/fldcw function is missing") &&
         expect(hasFnstcw, "x87 fnstcw did not fold to notdec.x87.fnstcw") &&
         expect(hasFldcw, "x87 fldcw did not fold to notdec.x87.fldcw") &&
         expect(!functionUsesGlobal(function, "FPUControlWord"),
                "x87 fnstcw/fldcw kept the FPUControlWord global") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fnstcw/fldcw folding");
}

// fstenv: six per-field STOREs of the FPU environment registers to
// RSP+0/4/8/0xc/0x12/0x14, mirroring the real Ghidra p-code.  Only the base
// address (the +0 STORE, whose address is not produced inside the group) is
// passed to the library; the library writes the real 28-byte layout.
void addX87FstenvOps(notdec::bin2llvm::PcodeProgram &program,
                     uint64_t address) {
  auto push = [&](notdec::bin2llvm::PcodeOpView op, uint64_t addr,
                  const std::string &mnemonic) {
    op.Address = addr;
    op.InstructionSize = 1;
    op.Mnemonic = mnemonic;
    program.Ops.push_back(op);
  };

  const uint32_t offsets[6] = {0x0, 0x4, 0x8, 0xc, 0x12, 0x14};
  const uint64_t fpuOffsets[6] = {0x10a0, 0x10a2, 0x10a4, 0x10b0, 0x10a6,
                                  0x10a8};
  const uint32_t sizes[6] = {2, 2, 2, 8, 2, 8};
  for (int index = 0; index < 6; ++index) {
    notdec::bin2llvm::PcodeOpView addrOp;
    notdec::bin2llvm::PcodeOpView store;
    notdec::bin2llvm::VarnodeView addrVar;
    if (offsets[index] == 0) {
      addrVar = registerVarnode(0x20, 8, "RSP");
    } else {
      addrOp.Opcode = notdec::bin2llvm::PcodeOpcode::IntAdd;
      addrOp.OpcodeName = "INT_ADD";
      addrOp.Output = uniqueVarnode(0x7000 + index * 0x10, 8);
      addrOp.Inputs.push_back(registerVarnode(0x20, 8, "RSP"));
      addrOp.Inputs.push_back(constVarnode(offsets[index], 8));
      push(addrOp, address, "FSTENV");
      addrVar = *addrOp.Output;
    }
    store.Opcode = notdec::bin2llvm::PcodeOpcode::Store;
    store.OpcodeName = "STORE";
    store.Inputs.push_back(constVarnode(0x558a4c827b20, 8));
    store.Inputs.push_back(addrVar);
    store.Inputs.push_back(registerVarnode(fpuOffsets[index], sizes[index],
                                           "FPUEnv"));
    push(store, address, "FSTENV");
  }
}

bool testX87FstenvFoldsToIntrinsicCall() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FstenvOps(program, 0x1000);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fstenv";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasFstenv = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr || call->getCalledFunction() == nullptr) {
          continue;
        }
        hasFstenv |=
            call->getCalledFunction()->getName() == "notdec.x87.fstenv";
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fstenv function is missing") &&
         expect(hasFstenv, "x87 fstenv did not fold to notdec.x87.fstenv") &&
         expect(!functionUsesGlobal(function, "FPUControlWord") &&
                    !functionUsesGlobal(function, "FPUStatusWord") &&
                    !functionUsesGlobal(function, "FPUTagWord"),
                "x87 fstenv kept FPU environment register globals") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fstenv folding");
}

// fldenv: six memory LOADs feeding the FPU environment registers.  The
// library reads the image through the base pointer, so the LOADs and the
// register writes are suppressed.
void addX87FldenvOps(notdec::bin2llvm::PcodeProgram &program,
                     uint64_t address) {
  auto push = [&](notdec::bin2llvm::PcodeOpView op, uint64_t addr,
                  const std::string &mnemonic) {
    op.Address = addr;
    op.InstructionSize = 1;
    op.Mnemonic = mnemonic;
    program.Ops.push_back(op);
  };

  const uint32_t offsets[6] = {0x0, 0x4, 0x8, 0xc, 0x12, 0x14};
  const uint64_t fpuOffsets[6] = {0x10a0, 0x10a2, 0x10a4, 0x10b0, 0x10a6,
                                  0x10a8};
  const uint32_t sizes[6] = {2, 2, 2, 8, 2, 8};
  for (int index = 0; index < 6; ++index) {
    notdec::bin2llvm::PcodeOpView addrOp;
    notdec::bin2llvm::PcodeOpView load;
    notdec::bin2llvm::PcodeOpView copy;
    notdec::bin2llvm::VarnodeView addrVar;
    if (offsets[index] == 0) {
      addrVar = registerVarnode(0x20, 8, "RSP");
    } else {
      addrOp.Opcode = notdec::bin2llvm::PcodeOpcode::IntAdd;
      addrOp.OpcodeName = "INT_ADD";
      addrOp.Output = uniqueVarnode(0x8000 + index * 0x10, 8);
      addrOp.Inputs.push_back(registerVarnode(0x20, 8, "RSP"));
      addrOp.Inputs.push_back(constVarnode(offsets[index], 8));
      push(addrOp, address, "FLDENV");
      addrVar = *addrOp.Output;
    }
    load.Opcode = notdec::bin2llvm::PcodeOpcode::Load;
    load.OpcodeName = "LOAD";
    load.Output = uniqueVarnode(0x9000 + index * 0x10, sizes[index]);
    load.Inputs.push_back(constVarnode(0x558a4c827b20, 8));
    load.Inputs.push_back(addrVar);
    push(load, address, "FLDENV");
    copy.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
    copy.OpcodeName = "COPY";
    copy.Output = registerVarnode(fpuOffsets[index], sizes[index], "FPUEnv");
    copy.Inputs.push_back(*load.Output);
    push(copy, address, "FLDENV");
  }
}

bool testX87FldenvFoldsToIntrinsicCall() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FldenvOps(program, 0x1000);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fldenv";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasFldenv = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr || call->getCalledFunction() == nullptr) {
          continue;
        }
        hasFldenv |=
            call->getCalledFunction()->getName() == "notdec.x87.fldenv";
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fldenv function is missing") &&
         expect(hasFldenv, "x87 fldenv did not fold to notdec.x87.fldenv") &&
         expect(!functionUsesGlobal(function, "FPUControlWord") &&
                    !functionUsesGlobal(function, "FPUStatusWord") &&
                    !functionUsesGlobal(function, "FPUTagWord"),
                "x87 fldenv kept FPU environment register globals") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fldenv folding");
}

void addX87FabsChsOps(notdec::bin2llvm::PcodeProgram &program,
                      uint64_t address) {
  auto push = [&](notdec::bin2llvm::PcodeOpView op, uint64_t addr,
                  const std::string &mnemonic) {
    op.Address = addr;
    op.InstructionSize = 1;
    op.Mnemonic = mnemonic;
    program.Ops.push_back(op);
  };

  notdec::bin2llvm::PcodeOpView absOp;
  absOp.Opcode = notdec::bin2llvm::PcodeOpcode::FloatAbs;
  absOp.OpcodeName = "FLOAT_ABS";
  absOp.Output = registerVarnode(0x1100, 10, "ST0");
  absOp.Inputs.push_back(registerVarnode(0x1100, 10, "ST0"));
  push(absOp, address, "FABS");

  notdec::bin2llvm::PcodeOpView chsOp;
  chsOp.Opcode = notdec::bin2llvm::PcodeOpcode::FloatNeg;
  chsOp.OpcodeName = "FLOAT_NEG";
  chsOp.Output = registerVarnode(0x1100, 10, "ST0");
  chsOp.Inputs.push_back(registerVarnode(0x1100, 10, "ST0"));
  push(chsOp, address + 1, "FCHS");
}

bool testX87FabsChsFoldsToDirectUnary() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FabsChsOps(program, 0x1000);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fabs_chs";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  bool hasFabs = false;
  bool hasFchs = false;
  bool hasOldLibraryCall = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        hasFchs |= llvm::isa<llvm::UnaryOperator>(&instruction) &&
                   instruction.getOpcode() == llvm::Instruction::FNeg;
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          continue;
        }
        hasFabs |= callee->isIntrinsic() &&
                   callee->getIntrinsicID() == llvm::Intrinsic::fabs;
        hasOldLibraryCall |= callee->getName() == "notdec.x87.fabs" ||
                             callee->getName() == "notdec.x87.fchs";
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fabs/fchs function is missing") &&
         expect(hasFabs, "x87 fabs did not fold to llvm.fabs.f80") &&
         expect(hasFchs, "x87 fchs did not fold to fneg") &&
         expect(!hasOldLibraryCall,
                "x87 fabs/fchs still emitted a notdec.x87 library call") &&
         expect(functionUsesGlobal(function, "ST0"),
                "x87 fabs/fchs did not rewrite the ST0 window") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fabs/fchs window unary");
}

// --- unique 子切片读 / x87 FCMOVcc 回归测试的公共小工具 ---

bool functionCallsNamed(llvm::Function *function, const std::string &name,
                        bool prefix) {
  if (function == nullptr) {
    return false;
  }
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call == nullptr) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee == nullptr) {
        continue;
      }
      if (prefix ? callee->getName().starts_with(name)
                 : callee->getName() == name) {
        return true;
      }
    }
  }
  return false;
}

bool functionCallsUnknown(llvm::Function *function) {
  return functionCallsNamed(function, "notdec.unknown", true);
}

bool functionPeeksX87Slot(llvm::Function *function, uint64_t slot) {
  if (function == nullptr) {
    return false;
  }
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call == nullptr || call->arg_size() != 1) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee == nullptr || callee->getName() != "notdec.x87.peek") {
        continue;
      }
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0))) {
        if (constant->getZExtValue() == slot) {
          return true;
        }
      }
    }
  }
  return false;
}

unsigned countSelects(llvm::Function *function) {
  unsigned selects = 0;
  if (function == nullptr) {
    return selects;
  }
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
      selects += llvm::isa<llvm::SelectInst>(&instruction) ? 1 : 0;
    }
  }
  return selects;
}

notdec::bin2llvm::PcodeOpView uniqueSliceCopyOp(
    uint64_t address, uint64_t outputOffset, uint32_t outputSize,
    uint64_t inputOffset, uint32_t inputSize) {
  notdec::bin2llvm::PcodeOpView op;
  op.Address = address;
  op.InstructionSize = 1;
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  op.OpcodeName = "COPY";
  op.Output = uniqueVarnode(outputOffset, outputSize);
  op.Inputs.push_back(uniqueVarnode(inputOffset, inputSize));
  return op;
}

void addX87FlagRegisters(notdec::bin2llvm::PcodeProgram &program) {
  program.Registers.push_back({"register", 0x200, 1, "CF"});
  program.Registers.push_back({"register", 0x202, 1, "PF"});
  program.Registers.push_back({"register", 0x206, 1, "ZF"});
}

// 模拟 Ghidra 的 FCMOVcc p-code 形状：指令内 CBRANCH 守卫下的
// ST0 = COPY st(i)，全部 op 同地址、带助记符。
void addX87FcmovOps(notdec::bin2llvm::PcodeProgram &program, uint64_t address,
                    const std::string &mnemonic, uint32_t slotIndex,
                    bool withInternalCbranch, uint64_t internalTarget) {
  if (withInternalCbranch) {
    notdec::bin2llvm::PcodeOpView cbranch;
    cbranch.Address = address;
    cbranch.InstructionSize = 2;
    cbranch.Mnemonic = mnemonic;
    cbranch.Opcode = notdec::bin2llvm::PcodeOpcode::CBranch;
    cbranch.OpcodeName = "CBRANCH";
    notdec::bin2llvm::VarnodeView target;
    target.Space = "ram";
    target.Offset = internalTarget;
    target.Size = 8;
    cbranch.Inputs.push_back(std::move(target));
    cbranch.Inputs.push_back(constVarnode(1, 1));
    program.Ops.push_back(cbranch);
  }
  notdec::bin2llvm::PcodeOpView copy = x87StackCopyOp(
      address, 2, 0x1100, 0x1100 + slotIndex * 0x10, "ST0",
      "ST" + std::to_string(slotIndex));
  copy.Mnemonic = mnemonic;
  program.Ops.push_back(copy);
}

bool checkUniqueSubSliceRead(bool bigEndian) {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.IsBigEndian = bigEndian;

  // 16 字节宽写读入一个非常量值（LOAD 的结果不会被折叠掉 lshr/trunc）。
  notdec::bin2llvm::PcodeOpView load;
  load.Address = 0x1000;
  load.InstructionSize = 4;
  load.Opcode = notdec::bin2llvm::PcodeOpcode::Load;
  load.OpcodeName = "LOAD";
  load.Output = uniqueVarnode(0x7500, 16);
  load.Inputs.push_back(constVarnode(0, 8));
  load.Inputs.push_back(ramVarnode(0x3000, 8));
  program.Ops.push_back(load);
  // 低 8 字节与高 8 字节的子切片读，落到各自不重叠的 unique 槽里留痕。
  program.Ops.push_back(uniqueSliceCopyOp(0x1004, 0x7510, 8, 0x7500, 8));
  program.Ops.push_back(uniqueSliceCopyOp(0x1005, 0x7518, 8, 0x7508, 8));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName =
      bigEndian ? "unique_subslice_be" : "unique_subslice_le";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  std::vector<unsigned> truncSeq;
  std::vector<unsigned> lshr64Seq;
  unsigned sequence = 0;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction :
           block.instructionsWithoutDebug()) {
        ++sequence;
        if (llvm::isa<llvm::TruncInst>(&instruction)) {
          truncSeq.push_back(sequence);
        }
        if (auto *binary =
                llvm::dyn_cast<llvm::BinaryOperator>(&instruction);
            binary != nullptr &&
            binary->getOpcode() == llvm::Instruction::LShr) {
          if (auto *shift = llvm::dyn_cast<llvm::ConstantInt>(
                  binary->getOperand(1))) {
            if (shift->getZExtValue() == 64) {
              lshr64Seq.push_back(sequence);
            }
          }
        }
      }
    }
  }

  // 小端：低切片位移 0（先 trunc）、高切片 lshr 64 后 trunc；
  // 大端反之。用两条 trunc 与一条 lshr 的相对顺序区分字节序是否对齐。
  bool orderOk = lshr64Seq.size() == 1 && truncSeq.size() == 2 &&
                 (bigEndian ? (lshr64Seq[0] < truncSeq[0])
                            : (lshr64Seq[0] > truncSeq[0]));
  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "unique sub-slice function is missing") &&
         expect(!functionCallsUnknown(function),
                "unique sub-slice read fell back to notdec.unknown") &&
         expect(orderOk,
                bigEndian ? "big-endian unique sub-slice shift was wrong"
                          : "little-endian unique sub-slice shift was wrong") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after unique sub-slice read");
}

bool testUniqueSubSliceReadExtractsLowAndHighSlices() {
  return checkUniqueSubSliceRead(false) && checkUniqueSubSliceRead(true);
}

bool testUniqueOverlappingWriteInvalidatesStaleEntry() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Registers.push_back({"register", 0x0, 8, "RAX"});

  notdec::bin2llvm::PcodeOpView write8;
  write8.Address = 0x1000;
  write8.InstructionSize = 1;
  write8.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  write8.OpcodeName = "COPY";
  write8.Output = uniqueVarnode(0x7500, 8);
  write8.Inputs.push_back(constVarnode(0x1111, 8));
  program.Ops.push_back(write8);

  notdec::bin2llvm::PcodeOpView write16;
  write16.Address = 0x1001;
  write16.InstructionSize = 1;
  write16.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  write16.OpcodeName = "COPY";
  write16.Output = uniqueVarnode(0x7500, 16);
  write16.Inputs.push_back(constVarnode(0x2222, 16));
  program.Ops.push_back(write16);

  notdec::bin2llvm::PcodeOpView read8;
  read8.Address = 0x1002;
  read8.InstructionSize = 1;
  read8.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  read8.OpcodeName = "COPY";
  read8.Output = registerVarnode(0x0, 8, "RAX");
  read8.Inputs.push_back(uniqueVarnode(0x7500, 8));
  program.Ops.push_back(read8);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "unique_overlap_invalidate";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;
  llvm::GlobalVariable *rax =
      module ? module->getGlobalVariable("RAX") : nullptr;

  bool storedNew = false;
  bool storedStale = false;
  if (function != nullptr && rax != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction :
           block.instructionsWithoutDebug()) {
        auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
        if (store == nullptr ||
            store->getPointerOperand()->stripPointerCasts() != rax) {
          continue;
        }
        if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(
                store->getValueOperand())) {
          storedNew |= constant->getZExtValue() == 0x2222;
          storedStale |= constant->getZExtValue() == 0x1111;
        }
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "unique overlap function is missing") &&
         expect(storedNew,
                "overlapping unique write did not supply the new 0x2222") &&
         expect(!storedStale,
                "overlapping unique write kept the stale 0x1111 entry") &&
         expect(!functionCallsUnknown(function),
                "unique overlap read fell back to notdec.unknown") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after unique overlap invalidation");
}

bool testUniqueUncoveredReadFallsBackToUnknown() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);

  notdec::bin2llvm::PcodeOpView write8;
  write8.Address = 0x1000;
  write8.InstructionSize = 1;
  write8.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  write8.OpcodeName = "COPY";
  write8.Output = uniqueVarnode(0x7500, 8);
  write8.Inputs.push_back(constVarnode(0x1111, 8));
  program.Ops.push_back(write8);
  // 读宽于已缓存条目、以及起点偏移未被覆盖的子切片，都必须保守回退。
  program.Ops.push_back(uniqueSliceCopyOp(0x1001, 0x7510, 16, 0x7500, 16));
  program.Ops.push_back(uniqueSliceCopyOp(0x1002, 0x7520, 8, 0x7504, 8));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "unique_uncovered_fallback";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "unique uncovered function is missing") &&
         expect(functionCallsNamed(function, "notdec.unknown.i128", false),
                "16-byte read beyond the cached 8-byte entry did not fall "
                "back to notdec.unknown") &&
         expect(functionCallsNamed(function, "notdec.unknown.i64", false),
                "offset sub-slice read did not fall back to notdec.unknown") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after unique uncovered fallback");
}

bool checkAArch64CselUniqueJoin(bool constantSecondBranch) {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Registers.push_back({"register", 0x0, 8, "x0"});
  program.Registers.push_back({"register", 0x8, 8, "x1"});
  program.Registers.push_back({"register", 0x10, 8, "x2"});
  program.Registers.push_back({"register", 0x18, 8, "x3"});
  using notdec::bin2llvm::PcodeOpcode;

  auto makeOp = [](PcodeOpcode opcode, const char *name,
                   std::optional<notdec::bin2llvm::VarnodeView> output,
                   std::vector<notdec::bin2llvm::VarnodeView> inputs) {
    notdec::bin2llvm::PcodeOpView view;
    view.Address = 0x1000;
    view.InstructionSize = 4;
    view.Opcode = opcode;
    view.OpcodeName = name;
    view.Output = std::move(output);
    view.Inputs = std::move(inputs);
    return view;
  };

  const auto tmp = uniqueVarnode(0x100, 8);
  const auto cond = registerVarnode(0x18, 8, "x3");
  const auto x0 = registerVarnode(0x0, 8, "x0");
  const auto x1 = registerVarnode(0x8, 8, "x1");
  const auto x2 = registerVarnode(0x10, 8, "x2");

  // Block A: tmp = x1; CBRANCH +3 -> op4 (Block C), false -> op2 (Block B).
  program.Ops.push_back(
      makeOp(PcodeOpcode::Copy, "COPY", tmp, {x1}));
  program.Ops.push_back(
      makeOp(PcodeOpcode::CBranch, "CBRANCH", std::nullopt,
             {constVarnode(3, 1), cond}));
  // Block B: tmp = x2 (or constant 0); BRANCH +1 -> op4 (Block C).
  if (constantSecondBranch) {
    program.Ops.push_back(
        makeOp(PcodeOpcode::Copy, "COPY", tmp, {constVarnode(0, 8)}));
  } else {
    program.Ops.push_back(
        makeOp(PcodeOpcode::Copy, "COPY", tmp, {x2}));
  }
  program.Ops.push_back(makeOp(PcodeOpcode::Branch, "BRANCH", std::nullopt,
                               {constVarnode(1, 1)}));
  // Block C: x0 = tmp; return.
  program.Ops.push_back(makeOp(PcodeOpcode::Copy, "COPY", x0, {tmp}));
  program.Ops.push_back(makeOp(PcodeOpcode::Return, "RETURN", std::nullopt,
                               {constVarnode(0, 8)}));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName =
      constantSecondBranch ? "aarch64_csel_const_join"
                           : "aarch64_csel_reg_join";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1001);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;
  if (!expect(module != nullptr, errorMessage) ||
      !expect(function != nullptr, "AArch64 csel join function is missing")) {
    return false;
  }

  llvm::GlobalVariable *x1Global = module->getGlobalVariable("x1");
  llvm::GlobalVariable *x2Global = module->getGlobalVariable("x2");
  llvm::GlobalVariable *x0Global = module->getGlobalVariable("x0");
  llvm::PHINode *joinPhi = nullptr;
  bool phiHasX1 = false;
  bool phiHasX2 = false;
  bool phiHasZero = false;
  bool storeUsesPhi = false;
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
      if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&instruction)) {
        if (phi->getNumIncomingValues() == 2) {
          joinPhi = phi;
        }
        continue;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      if (store != nullptr && x0Global != nullptr &&
          store->getPointerOperand()->stripPointerCasts() == x0Global &&
          llvm::isa<llvm::PHINode>(store->getValueOperand())) {
        storeUsesPhi = true;
      }
    }
  }
  if (joinPhi != nullptr) {
    for (llvm::Value *incoming : joinPhi->incoming_values()) {
      if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(incoming)) {
        phiHasZero |= constant->isZero();
        continue;
      }
      auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(incoming);
      if (load == nullptr) {
        continue;
      }
      llvm::Value *pointer = load->getPointerOperand()->stripPointerCasts();
      phiHasX1 |= pointer == x1Global;
      phiHasX2 |= pointer == x2Global;
    }
  }

  bool ok =
      expect(joinPhi != nullptr,
             "AArch64 csel unique definitions did not join with a PHI") &&
      expect(!functionCallsUnknown(function),
             "AArch64 csel unique join fell back to notdec.unknown") &&
      expect(storeUsesPhi,
             "AArch64 csel join value was not stored to x0");
  if (constantSecondBranch) {
    ok &= expect(phiHasX1,
                 "constant csel branch lost the x1 incoming value") &&
          expect(phiHasZero,
                 "constant csel branch lost the i64 0 incoming value") &&
          expect(!phiHasX2,
                 "constant csel branch unexpectedly used x2");
  } else {
    ok &= expect(phiHasX1 && phiHasX2,
                 "register csel branch did not merge x1 and x2");
  }
  ok &= expect(!llvm::verifyModule(*module, &llvm::errs()),
               "module failed verifier after AArch64 csel unique join");
  return ok;
}

bool testAArch64CselUniqueJoinProducesPhi() {
  return checkAArch64CselUniqueJoin(false);
}

bool testAArch64CselConstantBranchUniqueJoinProducesPhi() {
  return checkAArch64CselUniqueJoin(true);
}

bool testX87FcmovDeepSlotLowersToPeekSelectWithoutSplit() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FlagRegisters(program);
  addX87FcmovOps(program, 0x1000, "FCMOVBE", 2, true, 0x1002);
  addX87FcmovOps(program, 0x1002, "FCMOVNBE", 3, true, 0x1004);
  program.Ops.push_back(returnOp(0x1004));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fcmov_deep_slot";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1005);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  unsigned nativeBlocks = 0;
  bool hasInternalBlock = false;
  std::vector<llvm::SelectInst *> selects;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      nativeBlocks += block.getName() == "bb_1000" ? 1 : 0;
      hasInternalBlock |= block.getName().starts_with("bb_1000") &&
                          block.getName() != "bb_1000";
      for (llvm::Instruction &instruction :
           block.instructionsWithoutDebug()) {
        if (auto *select = llvm::dyn_cast<llvm::SelectInst>(&instruction)) {
          selects.push_back(select);
        }
      }
    }
  }

  // FCMOVNBE 的条件必须是 !(CF | ZF)：select 条件为 xor(or(CF, ZF), true)。
  bool nbeConditionNegatesOr = false;
  if (selects.size() == 2) {
    if (auto *xorOp =
            llvm::dyn_cast<llvm::BinaryOperator>(selects[1]->getCondition());
        xorOp != nullptr &&
        xorOp->getOpcode() == llvm::Instruction::Xor) {
      auto *last = llvm::dyn_cast<llvm::ConstantInt>(xorOp->getOperand(1));
      auto *orOp =
          llvm::dyn_cast<llvm::BinaryOperator>(xorOp->getOperand(0));
      nbeConditionNegatesOr =
          last != nullptr && last->getZExtValue() == 1 &&
          orOp != nullptr &&
          orOp->getOpcode() == llvm::Instruction::Or;
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fcmov deep function is missing") &&
         expect(nativeBlocks == 1 && !hasInternalBlock,
                "x87 fcmov internal CBRANCH split the native block") &&
         expect(!functionCallsUnknown(function),
                "x87 fcmov fell back to notdec.unknown") &&
         expect(functionPeeksX87Slot(function, 2),
                "x87 fcmovbe st(2) did not peek slot 2") &&
         expect(functionPeeksX87Slot(function, 3),
                "x87 fcmovnbe st(3) did not peek slot 3") &&
         expect(selects.size() == 2,
                "x87 fcmov did not emit exactly two selects") &&
         expect(nbeConditionNegatesOr,
                "x87 fcmovnbe condition is not !(CF|ZF)") &&
         expect(functionUsesGlobal(function, "ST0"),
                "x87 fcmov did not rewrite the ST0 window") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after x87 fcmovcc window move");
}

bool checkX87FcmovSingle(const std::string &mnemonic, uint32_t slot,
                         unsigned expectedSelects, bool expectedST1,
                         bool expectedCF, bool expectedZF) {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FlagRegisters(program);
  addX87FcmovOps(program, 0x1000, mnemonic, slot, false, 0);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fcmov_single";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "x87 fcmov single function is missing") &&
         expect(countSelects(function) == expectedSelects,
                mnemonic + " emitted the wrong number of selects") &&
         expect(!functionCallsNamed(function, "notdec.x87.peek", true),
                mnemonic + " called notdec.x87.peek for a window slot") &&
         expect(functionUsesGlobal(function, "ST1") == expectedST1,
                mnemonic + " ST1 window use did not match the slot") &&
         expect(functionUsesGlobal(function, "CF") == expectedCF,
                mnemonic + " CF read did not match its condition") &&
         expect(functionUsesGlobal(function, "ZF") == expectedZF,
                mnemonic + " ZF read did not match its condition") &&
         expect(!functionCallsUnknown(function),
                mnemonic + " fell back to notdec.unknown") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after single x87 fcmovcc");
}

bool testX87FcmovWindowSlotAndSelfNoop() {
  // st(1) 在窗口内：读 @ST1、不 peek、条件只读 CF（FCMOVB），发一条 select。
  bool windowSlot =
      checkX87FcmovSingle("FCMOVB", 1, 1, true, true, false);
  // st(0) 自移动是无操作：不发 select、不读 CF/ZF、不 peek。
  bool selfNoop =
      checkX87FcmovSingle("FCMOVBE", 0, 0, false, false, false);
  return windowSlot && selfNoop;
}

bool testX87MalformedFcmovIsConservativelySkipped() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  addX87FlagRegisters(program);

  // 助记符是 FCMOVBE、也碰到 x87 栈，但没有 ST0 = COPY st(i) 的写回形状：
  // classify 必须保守跳过，不发 select / peek，普通路径继续降低。
  notdec::bin2llvm::PcodeOpView copy;
  copy.Address = 0x1000;
  copy.InstructionSize = 2;
  copy.Mnemonic = "FCMOVBE";
  copy.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  copy.OpcodeName = "COPY";
  copy.Output = uniqueVarnode(0x6000, 10);
  copy.Inputs.push_back(registerVarnode(0x1100, 10, "ST0"));
  program.Ops.push_back(copy);

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "x87_fcmov_malformed";

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "malformed x87 fcmov function is missing") &&
         expect(countSelects(function) == 0,
                "malformed x87 fcmov emitted a select") &&
         expect(!functionCallsNamed(function, "notdec.x87.peek", true),
                "malformed x87 fcmov called notdec.x87.peek") &&
         expect(functionUsesGlobal(function, "ST0"),
                "malformed x87 fcmov fallback did not read ST0") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after malformed x87 fcmovcc skip");
}

// x86 bsr 形状的指令内 p-code 循环：count 初值 2，循环头算 RCX >> count，
// 非零跳 done，否则 count = count - 1 后回边回循环头，done 处 RAX = count。
// 线性 SSA 缓存看不到回边（循环头先于回边体生成），会把头部的右移量烤成
// 初值常量 2、把出口烤成 1，整个循环退化成空死循环（O0/cat FUN_3fe0
// 原地：右移 63、store 62）。物化 + mem2reg 后循环头应有自引用 phi，
// 右移量必须是该 phi，且 phi 的一条入边是初值常量。
bool testIntraInstructionLoopUniqueBackEdge() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Registers.push_back({"register", 0x30, 8, "RCX"});
  program.Registers.push_back({"register", 0x38, 8, "RAX"});

  auto makeOp = [](notdec::bin2llvm::PcodeOpcode opcode, const char *name,
                   std::optional<notdec::bin2llvm::VarnodeView> output,
                   std::vector<notdec::bin2llvm::VarnodeView> inputs) {
    notdec::bin2llvm::PcodeOpView view;
    view.Address = 0x1000;
    view.InstructionSize = 3;
    view.Opcode = opcode;
    view.OpcodeName = name;
    view.Output = std::move(output);
    view.Inputs = std::move(inputs);
    return view;
  };

  const auto count = uniqueVarnode(0x300, 8);
  const auto shifted = uniqueVarnode(0x308, 8);
  const auto condA = uniqueVarnode(0x310, 1);
  const auto condB = uniqueVarnode(0x318, 1);
  const auto rcx = registerVarnode(0x30, 8, "RCX");
  const auto rax = registerVarnode(0x38, 8, "RAX");
  using notdec::bin2llvm::PcodeOpcode;

  // 0: count = 2
  program.Ops.push_back(
      makeOp(PcodeOpcode::Copy, "COPY", count, {constVarnode(2, 8)}));
  // 1: shifted = RCX >> count
  program.Ops.push_back(
      makeOp(PcodeOpcode::IntRight, "INT_RIGHT", shifted, {rcx, count}));
  // 2: condA = shifted != 0
  program.Ops.push_back(makeOp(PcodeOpcode::IntNotEqual, "INT_NOT_EQUAL",
                               condA, {shifted, constVarnode(0, 8)}));
  // 3: CBRANCH +6 -> op 9 (done) if condA
  program.Ops.push_back(makeOp(PcodeOpcode::CBranch, "CBRANCH", std::nullopt,
                               {constVarnode(6, 1), condA}));
  // 4: <start> shifted = RCX >> count
  program.Ops.push_back(
      makeOp(PcodeOpcode::IntRight, "INT_RIGHT", shifted, {rcx, count}));
  // 5: condB = shifted != 0
  program.Ops.push_back(makeOp(PcodeOpcode::IntNotEqual, "INT_NOT_EQUAL",
                               condB, {shifted, constVarnode(0, 8)}));
  // 6: CBRANCH +3 -> op 9 (done) if condB
  program.Ops.push_back(makeOp(PcodeOpcode::CBranch, "CBRANCH", std::nullopt,
                               {constVarnode(3, 1), condB}));
  // 7: count = count - 1
  program.Ops.push_back(makeOp(PcodeOpcode::IntSub, "INT_SUB", count,
                               {count, constVarnode(1, 8)}));
  // 8: BRANCH -4 -> op 4 (<start>)
  program.Ops.push_back(makeOp(PcodeOpcode::Branch, "BRANCH", std::nullopt,
                               {constVarnode(0xfc, 1)}));
  // 9: <done> RAX = count
  program.Ops.push_back(makeOp(PcodeOpcode::Copy, "COPY", rax, {count}));
  program.Ops.push_back(returnOp(0x1003));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "intra_loop_unique_back_edge";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1004);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;

  // 第一遍：找自引用 phi（一条入边是 count-1，另一条是初值常量 2）。
  llvm::PHINode *loopPhi = nullptr;
  llvm::BinaryOperator *decrement = nullptr;
  bool phiHasInitialTwo = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &inst : block) {
        auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst);
        if (phi == nullptr || loopPhi != nullptr) {
          continue;
        }
        for (llvm::Value *incoming : phi->incoming_values()) {
          if (auto *sub = llvm::dyn_cast<llvm::BinaryOperator>(incoming);
              sub != nullptr && sub->getOpcode() == llvm::Instruction::Sub &&
              sub->getOperand(0) == phi) {
            loopPhi = phi;
            decrement = sub;
          }
          if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(incoming);
              constant != nullptr && constant->getZExtValue() == 2) {
            phiHasInitialTwo = true;
          }
        }
      }
    }
  }

  // 第二遍：循环头的右移量必须是该 phi，而不是被烤死的常量 2。
  llvm::BinaryOperator *headShift = nullptr;
  bool headShiftByConstant = false;
  if (function != nullptr && loopPhi != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &inst : block) {
        auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
        if (binary == nullptr ||
            binary->getOpcode() != llvm::Instruction::LShr) {
          continue;
        }
        if (binary->getOperand(1) == loopPhi) {
          headShift = binary;
        }
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
            constant != nullptr && constant->getZExtValue() == 2 &&
            binary->getParent() == loopPhi->getParent()) {
          headShiftByConstant = true;
        }
      }
    }
  }

  bool bodyBlockHasWork = decrement != nullptr && loopPhi != nullptr &&
                          decrement->getParent() != loopPhi->getParent();
  if (function == nullptr || loopPhi == nullptr || decrement == nullptr ||
      headShift == nullptr) {
    if (module != nullptr) {
      module->print(llvm::errs(), nullptr);
    }
  }
  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr,
                "intra-instruction loop function is missing") &&
         expect(loopPhi != nullptr,
                "unique loop counter was not lifted to a self-referential phi") &&
         expect(phiHasInitialTwo,
                "loop phi lost the initial count=2 incoming value") &&
         expect(bodyBlockHasWork,
                "loop body block lost the count=count-1 decrement") &&
         expect(headShift != nullptr,
                "loop head shift does not use the loop counter phi") &&
         expect(!headShiftByConstant,
                "loop head shift was folded to the initial constant count") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after intra-instruction loop lowering");
}

void stampBitScanOp(notdec::bin2llvm::PcodeOpView &op, uint64_t address,
                    uint64_t instructionSize, const char *mnemonic,
                    const char *body) {
  op.Address = address;
  op.InstructionSize = instructionSize;
  op.Mnemonic = mnemonic;
  op.Body = body;
}

void appendMoveImmediate(notdec::bin2llvm::PcodeProgram &program,
                         uint64_t address, uint64_t instructionSize,
                         const notdec::bin2llvm::VarnodeView &destination,
                         uint64_t value) {
  notdec::bin2llvm::PcodeOpView op;
  stampBitScanOp(op, address, instructionSize, "MOV", "imm, REG");
  op.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  op.OpcodeName = "COPY";
  op.Output = destination;
  op.Inputs.push_back(constVarnode(value, destination.Size));
  program.Ops.push_back(std::move(op));
}

void appendMov32ZeroExtend(notdec::bin2llvm::PcodeProgram &program,
                           uint64_t address, uint64_t instructionSize,
                           const notdec::bin2llvm::VarnodeView &destination32,
                           const notdec::bin2llvm::VarnodeView &destination64,
                           uint64_t value) {
  notdec::bin2llvm::PcodeOpView copy;
  stampBitScanOp(copy, address, instructionSize, "MOV", "imm32, REG32");
  copy.Opcode = notdec::bin2llvm::PcodeOpcode::Copy;
  copy.OpcodeName = "COPY";
  copy.Output = destination32;
  copy.Inputs.push_back(constVarnode(value, 4));
  program.Ops.push_back(std::move(copy));

  notdec::bin2llvm::PcodeOpView extend;
  stampBitScanOp(extend, address, instructionSize, "MOV", "imm32, REG32");
  extend.Opcode = notdec::bin2llvm::PcodeOpcode::IntZExt;
  extend.OpcodeName = "INT_ZEXT";
  extend.Output = destination64;
  extend.Inputs.push_back(destination32);
  program.Ops.push_back(std::move(extend));
}

// 生成与 Ghidra Sleigh x86 BSR/BSF 一致的指令内 p-code 形态：
// bitIndex 初值/自增循环、ZF = (src == 0)、CBRANCH 到 <done>、<done> 写回
// destination；32 位 x64 目的再附带 check_Reg32_dest 的 zero-extend 写回。
void appendBitScanGroup(
    notdec::bin2llvm::PcodeProgram &program, uint64_t address,
    uint64_t instructionSize, const char *mnemonic, bool isBsf,
    uint32_t widthBytes, const notdec::bin2llvm::VarnodeView &source,
    const notdec::bin2llvm::VarnodeView &destination,
    const notdec::bin2llvm::VarnodeView &zeroFlag,
    const std::vector<notdec::bin2llvm::PcodeOpView> &sourceOps = {},
    const std::optional<notdec::bin2llvm::VarnodeView> &x64FullDestination =
        std::nullopt) {
  using notdec::bin2llvm::PcodeOpcode;
  for (notdec::bin2llvm::PcodeOpView op : sourceOps) {
    stampBitScanOp(op, address, instructionSize, mnemonic, "operand");
    program.Ops.push_back(std::move(op));
  }

  const notdec::bin2llvm::VarnodeView bitIndex =
      uniqueVarnode(0x500, widthBytes);
  const notdec::bin2llvm::VarnodeView shifted =
      uniqueVarnode(0x508, widthBytes);
  const notdec::bin2llvm::VarnodeView masked =
      uniqueVarnode(0x510, widthBytes);
  const notdec::bin2llvm::VarnodeView cond = uniqueVarnode(0x518, 1);
  std::vector<notdec::bin2llvm::PcodeOpView> ops;
  auto addOp = [&](PcodeOpcode opcode, const char *name,
                   std::optional<notdec::bin2llvm::VarnodeView> output,
                   std::vector<notdec::bin2llvm::VarnodeView> inputs) {
    notdec::bin2llvm::PcodeOpView op;
    op.Opcode = opcode;
    op.OpcodeName = name;
    op.Output = std::move(output);
    op.Inputs = std::move(inputs);
    ops.push_back(std::move(op));
  };

  const uint64_t initialIndex = isBsf ? 0 : (widthBytes * 8 - 1);
  addOp(PcodeOpcode::Copy, "COPY", bitIndex,
        {constVarnode(initialIndex, widthBytes)});
  addOp(PcodeOpcode::IntEqual, "INT_EQUAL", zeroFlag,
        {source, constVarnode(0, widthBytes)});
  addOp(PcodeOpcode::CBranch, "CBRANCH", std::nullopt,
        {constVarnode(0, 1), zeroFlag});
  const size_t startLocal = ops.size();
  addOp(PcodeOpcode::IntRight, "INT_RIGHT", shifted, {source, bitIndex});
  if (isBsf) {
    addOp(PcodeOpcode::IntAnd, "INT_AND", masked,
          {shifted, constVarnode(1, widthBytes)});
    addOp(PcodeOpcode::IntNotEqual, "INT_NOTEQUAL", cond,
          {masked, constVarnode(0, widthBytes)});
  } else {
    addOp(PcodeOpcode::IntNotEqual, "INT_NOTEQUAL", cond,
          {shifted, constVarnode(0, widthBytes)});
  }
  const size_t secondBranch = ops.size();
  addOp(PcodeOpcode::CBranch, "CBRANCH", std::nullopt,
        {constVarnode(0, 1), cond});
  addOp(isBsf ? PcodeOpcode::IntAdd : PcodeOpcode::IntSub,
        isBsf ? "INT_ADD" : "INT_SUB", bitIndex,
        {bitIndex, constVarnode(1, widthBytes)});
  const size_t backBranch = ops.size();
  addOp(PcodeOpcode::Branch, "BRANCH", std::nullopt, {constVarnode(0, 1)});
  const size_t doneLocal = ops.size();
  addOp(PcodeOpcode::Copy, "COPY", destination, {bitIndex});
  if (x64FullDestination) {
    addOp(PcodeOpcode::IntZExt, "INT_ZEXT", *x64FullDestination,
          {destination});
  }
  auto patchTarget = [&](size_t branchIndex, size_t targetIndex) {
    int64_t delta = static_cast<int64_t>(targetIndex) -
                    static_cast<int64_t>(branchIndex);
    ops[branchIndex].Inputs[0] = constVarnode(
        static_cast<uint64_t>(delta) & 0xff, 1);
  };
  patchTarget(2, doneLocal);
  patchTarget(secondBranch, doneLocal);
  patchTarget(backBranch, startLocal);

  for (notdec::bin2llvm::PcodeOpView &op : ops) {
    stampBitScanOp(op, address, instructionSize, mnemonic, "src, dst");
    program.Ops.push_back(std::move(op));
  }
}

bool checkBitScanBsr64Structure() {
  using notdec::bin2llvm::PcodeOpcode;
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Registers.push_back({"register", 0x0, 8, "RAX"});
  program.Registers.push_back({"register", 0x0, 4, "EAX"});
  program.Registers.push_back({"register", 0x30, 8, "RSI"});
  program.Registers.push_back({"register", 0x30, 4, "ESI"});
  program.Registers.push_back({"register", 0x206, 1, "ZF"});

  const auto rax = registerVarnode(0x0, 8, "RAX");
  const auto eax = registerVarnode(0x0, 4, "EAX");
  const auto rsi = registerVarnode(0x30, 8, "RSI");
  const auto zf = registerVarnode(0x206, 1, "ZF");
  // mov $0x7f, %eax，保留 RSI 从全局读取以检查非恒定的 icmp/select 形态。
  appendMov32ZeroExtend(program, 0x1000, 5, eax, rax, 0x7f);
  appendBitScanGroup(program, 0x1008, 4, "BSR", false, 8, rsi, rax, zf);
  program.Ops.push_back(returnOp(0x1010));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "bsr64_structure";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1020);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;
  if (!expect(module != nullptr, errorMessage) ||
      !expect(function != nullptr, "64-bit bsr function is missing")) {
    return false;
  }

  llvm::CallInst *ctlzCall = nullptr;
  llvm::ICmpInst *zeroCompare = nullptr;
  llvm::BinaryOperator *bitIndexSub = nullptr;
  llvm::SelectInst *select = nullptr;
  llvm::ZExtInst *zfExt = nullptr;
  llvm::Instruction *raxStoreValue = nullptr;
  bool raxStored = false;
  llvm::GlobalVariable *raxGlobal = module->getGlobalVariable("RAX");
  llvm::GlobalVariable *zfGlobal = module->getGlobalVariable("ZF");
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      if (call->getIntrinsicID() == llvm::Intrinsic::ctlz) {
        ctlzCall = call;
      }
    }
    if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(&inst)) {
      if (cmp->getPredicate() == llvm::CmpInst::ICMP_EQ) {
        zeroCompare = cmp;
      }
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (binary->getOpcode() == llvm::Instruction::Sub) {
        bitIndexSub = binary;
      }
    }
    if (auto *sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
      select = sel;
    }
    if (auto *ext = llvm::dyn_cast<llvm::ZExtInst>(&inst)) {
      if (auto *sourceCmp = llvm::dyn_cast<llvm::ICmpInst>(
              ext->getOperand(0))) {
        if (sourceCmp == zeroCompare) {
          zfExt = ext;
        }
      }
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
          store->getPointerOperand()->stripPointerCasts());
      if (global == raxGlobal) {
        raxStored = true;
        raxStoreValue = llvm::dyn_cast<llvm::Instruction>(
            store->getValueOperand());
      }
    }
  }

  bool ctlzZeroPoison = false;
  bool ctlzTypeOk = false;
  if (ctlzCall != nullptr) {
    ctlzTypeOk = ctlzCall->getType()->isIntegerTy(64);
    auto *poisonFlag =
        llvm::dyn_cast<llvm::ConstantInt>(ctlzCall->getArgOperand(1));
    ctlzZeroPoison = poisonFlag != nullptr && poisonFlag->isOne();
  }
  bool compareZero = false;
  if (zeroCompare != nullptr && zeroCompare->getNumOperands() == 2) {
    auto *rhs = llvm::dyn_cast<llvm::ConstantInt>(
        zeroCompare->getOperand(1));
    compareZero = rhs != nullptr && rhs->isZero() &&
                  zeroCompare->getOperand(0)->getType()->isIntegerTy(64);
  }
  bool subFromMax = false;
  if (bitIndexSub != nullptr && ctlzCall != nullptr) {
    auto *maxIndex = llvm::dyn_cast<llvm::ConstantInt>(
        bitIndexSub->getOperand(0));
    subFromMax = maxIndex != nullptr && maxIndex->getZExtValue() == 63 &&
                 bitIndexSub->getOperand(1) == ctlzCall;
  }
  bool selectShape = false;
  if (select != nullptr && zeroCompare != nullptr &&
      bitIndexSub != nullptr) {
    auto *oldValue =
        llvm::dyn_cast<llvm::ConstantInt>(select->getTrueValue());
    selectShape = select->getCondition() == zeroCompare &&
                  select->getFalseValue() == bitIndexSub &&
                  oldValue != nullptr && oldValue->getZExtValue() == 0x7f;
  }

  return expect(ctlzCall != nullptr,
                "64-bit bsr did not emit llvm.ctlz") &&
         expect(ctlzTypeOk && ctlzZeroPoison,
                "64-bit bsr ctlz is not i64 with is_zero_poison=true") &&
         expect(zeroCompare != nullptr && compareZero,
                "64-bit bsr did not emit icmp eq src, 0") &&
         expect(subFromMax,
                "64-bit bsr did not compute 63 - ctlz(src)") &&
         expect(selectShape,
                "64-bit bsr did not select old RAX (0x7f) when src == 0") &&
         expect(raxStored && raxStoreValue == select,
                "64-bit bsr did not write selected value to RAX") &&
         expect(zfExt != nullptr && functionUsesGlobal(function, "ZF"),
                "64-bit bsr did not store zext(icmp eq src, 0) to ZF") &&
         expect(zfGlobal != nullptr,
                "64-bit bsr ZF global is missing") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after 64-bit bsr structure");
}

bool checkBitScanConstantCase(const char *functionName, bool isBsf,
                              bool width32, uint64_t oldFull, uint64_t srcValue,
                              uint64_t expectedDst, uint64_t expectedZf) {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Registers.push_back({"register", 0x0, 8, "RAX"});
  program.Registers.push_back({"register", 0x0, 4, "EAX"});
  program.Registers.push_back({"register", 0x30, 8, "RSI"});
  program.Registers.push_back({"register", 0x30, 4, "ESI"});
  program.Registers.push_back({"register", 0x206, 1, "ZF"});

  const auto rax = registerVarnode(0x0, 8, "RAX");
  const auto eax = registerVarnode(0x0, 4, "EAX");
  const auto rsi = registerVarnode(0x30, 8, "RSI");
  const auto esi = registerVarnode(0x30, 4, "ESI");
  const auto zf = registerVarnode(0x206, 1, "ZF");

  if (width32 || oldFull <= 0xffffffffULL) {
    appendMov32ZeroExtend(program, 0x1000, 5, eax, rax, oldFull);
  } else {
    appendMoveImmediate(program, 0x1000, 10, rax, oldFull);
  }
  if (width32) {
    appendMov32ZeroExtend(program, 0x1008, 5, esi, rsi, srcValue);
  } else {
    appendMoveImmediate(program, 0x1008, 10, rsi, srcValue);
  }
  if (width32) {
    appendBitScanGroup(program, 0x1010, 4, isBsf ? "BSF" : "BSR", isBsf, 4,
                       esi, eax, zf, {}, rax);
  } else {
    appendBitScanGroup(program, 0x1010, 4, isBsf ? "BSF" : "BSR", isBsf, 8,
                       rsi, rax, zf);
  }
  program.Ops.push_back(returnOp(0x1018));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = functionName;
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1020);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;
  if (!expect(module != nullptr, errorMessage) ||
      !expect(function != nullptr, "bit scan constant function is missing")) {
    return false;
  }
  if (!expect(!llvm::verifyModule(*module, &llvm::errs()),
              "module failed verifier before bit scan constant folding")) {
    return false;
  }

  llvm::CallInst *bitScanCall = nullptr;
  llvm::SelectInst *select = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      if (call->getIntrinsicID() ==
          (isBsf ? llvm::Intrinsic::cttz : llvm::Intrinsic::ctlz)) {
        bitScanCall = call;
      }
    }
    if (auto *sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
      select = sel;
    }
  }
  bool callShape = false;
  if (bitScanCall != nullptr) {
    auto *zeroUndef =
        llvm::dyn_cast<llvm::ConstantInt>(bitScanCall->getArgOperand(1));
    callShape = bitScanCall->getType()->isIntegerTy(width32 ? 32 : 64) &&
                zeroUndef != nullptr && zeroUndef->isOne();
  }
  if (!expect(bitScanCall != nullptr &&
                  expect(callShape,
                         "bit scan intrinsic has wrong width or is_zero_poison"),
              "bit scan intrinsic call is missing") ||
      !expect(select != nullptr, "bit scan select is missing")) {
    module->print(llvm::errs(), nullptr);
    return false;
  }

  llvm::Constant *folded = foldFunctionOutput(*function, select);
  auto *foldedInt = llvm::dyn_cast_or_null<llvm::ConstantInt>(folded);
  bool foldedOk = foldedInt != nullptr &&
                  foldedInt->getType()->isIntegerTy(64) &&
                  foldedInt->getZExtValue() == expectedDst;

  llvm::GlobalVariable *raxGlobal = module->getGlobalVariable("RAX");
  llvm::GlobalVariable *zfGlobal = module->getGlobalVariable("ZF");
  llvm::Constant *lastRaxValue = nullptr;
  llvm::Constant *zfValue = nullptr;
  bool sawRaxStore = false;
  bool sawZfStore = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        store->getPointerOperand()->stripPointerCasts());
    if (global == raxGlobal) {
      sawRaxStore = true;
      lastRaxValue =
          llvm::dyn_cast<llvm::Constant>(store->getValueOperand());
    }
    if (global == zfGlobal) {
      sawZfStore = true;
      zfValue = llvm::dyn_cast<llvm::Constant>(store->getValueOperand());
    }
  }
  auto *lastRaxInt = llvm::dyn_cast_or_null<llvm::ConstantInt>(lastRaxValue);
  auto *zfInt = llvm::dyn_cast_or_null<llvm::ConstantInt>(zfValue);

  if (foldedInt == nullptr || (sawRaxStore && lastRaxInt == nullptr) ||
      zfInt == nullptr) {
    function->print(llvm::errs());
  }
  return expect(foldedOk,
                "bit scan select did not constant fold to expected index") &&
         expect(sawRaxStore && lastRaxInt != nullptr &&
                    lastRaxInt->getZExtValue() == expectedDst,
                "bit scan final RAX store did not match expected value") &&
         expect(sawZfStore && zfInt != nullptr &&
                    zfInt->getZExtValue() == expectedZf,
                "bit scan ZF store did not match expected value") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after bit scan constant folding");
}

bool testBitScanBsr64ZeroPreservesDestination() {
  return checkBitScanBsr64Structure() &&
         checkBitScanConstantCase("bsr64_zero", false, false, 0x7f, 0, 0x7f,
                                  1) &&
         checkBitScanConstantCase("bsr64_nonzero", false, false, 0x7f, 0x10,
                                  4, 0);
}

bool testBitScanBsf64ZeroPreservesDestination() {
  return checkBitScanConstantCase("bsf64_zero", true, false, 0x7f, 0, 0x7f,
                                  1) &&
         checkBitScanConstantCase("bsf64_nonzero", true, false, 0x7f, 0x18,
                                  3, 0);
}

bool testBitScanBsr32X64PreservesHighBitsOnZero() {
  const uint64_t oldFull = 0x1122334455667788ULL;
  return checkBitScanConstantCase("bsr32_zero", false, true, oldFull, 0,
                                  oldFull, 1) &&
         checkBitScanConstantCase("bsr32_nonzero", false, true, oldFull, 0x10,
                                  4, 0);
}

bool testBitScanBsr64MemorySource() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Registers.push_back({"register", 0x0, 8, "RAX"});
  program.Registers.push_back({"register", 0x0, 4, "EAX"});
  program.Registers.push_back({"register", 0x30, 8, "RSI"});
  program.Registers.push_back({"register", 0x206, 1, "ZF"});

  const auto rax = registerVarnode(0x0, 8, "RAX");
  const auto eax = registerVarnode(0x0, 4, "EAX");
  const auto rsi = registerVarnode(0x30, 8, "RSI");
  const auto zf = registerVarnode(0x206, 1, "ZF");
  appendMov32ZeroExtend(program, 0x1000, 5, eax, rax, 0x7f);

  notdec::bin2llvm::PcodeOpView address;
  address.Opcode = notdec::bin2llvm::PcodeOpcode::IntAdd;
  address.OpcodeName = "INT_ADD";
  address.Output = uniqueVarnode(0x400, 8);
  address.Inputs.push_back(rsi);
  address.Inputs.push_back(constVarnode(8, 8));
  notdec::bin2llvm::PcodeOpView load;
  load.Opcode = notdec::bin2llvm::PcodeOpcode::Load;
  load.OpcodeName = "LOAD";
  load.Output = uniqueVarnode(0x408, 8);
  load.Inputs.push_back(constVarnode(0, 8));
  load.Inputs.push_back(uniqueVarnode(0x400, 8));
  appendBitScanGroup(program, 0x1010, 4, "BSR", false, 8,
                     uniqueVarnode(0x408, 8), rax, zf, {address, load});
  program.Ops.push_back(returnOp(0x1018));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "bsr64_memory_source";
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1020);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;
  if (!expect(module != nullptr, errorMessage) ||
      !expect(function != nullptr, "bsr memory source function is missing")) {
    return false;
  }
  bool hasCtlz = false;
  bool hasSelect = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      hasCtlz |= call->getIntrinsicID() == llvm::Intrinsic::ctlz;
    }
    hasSelect |= llvm::isa<llvm::SelectInst>(&inst);
  }
  return expect(hasCtlz,
                "bsr memory source did not emit llvm.ctlz") &&
         expect(hasSelect,
                "bsr memory source did not emit the zero-input select") &&
         expect(functionUsesGlobal(function, "notdec_ram"),
                "bsr memory source did not load from notdec_ram") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after bsr memory source lowering");
}

bool checkBitScanBsr16Case(const char *functionName, uint64_t srcValue,
                           uint64_t expectedDst, uint64_t expectedZf) {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Registers.push_back({"register", 0x0, 8, "RAX"});
  program.Registers.push_back({"register", 0x0, 2, "AX"});
  program.Registers.push_back({"register", 0x30, 8, "RSI"});
  program.Registers.push_back({"register", 0x30, 2, "SI"});
  program.Registers.push_back({"register", 0x206, 1, "ZF"});

  const auto rax = registerVarnode(0x0, 8, "RAX");
  const auto ax = registerVarnode(0x0, 2, "AX");
  const auto si = registerVarnode(0x30, 2, "SI");
  const auto zf = registerVarnode(0x206, 1, "ZF");
  const uint64_t oldFull = 0x1122334455667788ULL;
  appendMoveImmediate(program, 0x1000, 10, rax, oldFull);
  appendMoveImmediate(program, 0x1008, 5, si, srcValue);
  appendBitScanGroup(program, 0x1010, 4, "BSR", false, 2, si, ax, zf);
  program.Ops.push_back(returnOp(0x1018));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = functionName;
  config.EntryAddress = 0x1000;
  config.BlockRanges.emplace(0x1000, 0x1020);
  config.BlockSuccessors.emplace(0x1000, std::vector<uint64_t>{});

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;
  if (!expect(module != nullptr, errorMessage) ||
      !expect(function != nullptr, "bsr16 function is missing")) {
    return false;
  }
  llvm::SelectInst *select = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
      select = sel;
    }
  }
  if (!expect(select != nullptr, "bsr16 select is missing")) {
    return false;
  }
  llvm::Constant *folded = foldFunctionOutput(*function, select);
  auto *foldedInt = llvm::dyn_cast_or_null<llvm::ConstantInt>(folded);
  llvm::GlobalVariable *raxGlobal = module->getGlobalVariable("RAX");
  llvm::GlobalVariable *zfGlobal = module->getGlobalVariable("ZF");
  llvm::ConstantInt *lastRax = nullptr;
  llvm::ConstantInt *zfValue = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        store->getPointerOperand()->stripPointerCasts());
    if (global == raxGlobal) {
      lastRax =
          llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    }
    if (global == zfGlobal) {
      zfValue =
          llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    }
  }
  return expect(foldedInt != nullptr &&
                    foldedInt->getZExtValue() == expectedDst,
                "bsr16 select did not fold to expected value") &&
         expect(lastRax != nullptr &&
                    lastRax->getZExtValue() == expectedDst,
                "bsr16 RAX store lost high bits or low-bit result") &&
         expect(zfValue != nullptr &&
                    zfValue->getZExtValue() == expectedZf,
                "bsr16 ZF store did not match expected value") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after bsr16 lowering");
}

bool testBitScanBsr16PreservesUpperBits() {
  const uint64_t oldHigh = 0x1122334455660000ULL;
  return checkBitScanBsr16Case("bsr16_zero", 0,
                               0x1122334455667788ULL, 1) &&
         checkBitScanBsr16Case("bsr16_nonzero", 0x10, oldHigh | 4, 0);
}


bool testAArch64LinkRegisterCallReturnSuppression() {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  program.Registers.push_back({"register", 0x0, 8, "pc"});
  program.Registers.push_back({"register", 0x8, 8, "sp"});
  program.Registers.push_back({"register", 0x40f0, 8, "x30"});

  auto op = [&](uint64_t address, uint64_t instructionSize,
                notdec::bin2llvm::PcodeOpcode opcode,
                std::optional<notdec::bin2llvm::VarnodeView> output,
                std::vector<notdec::bin2llvm::VarnodeView> inputs) {
    notdec::bin2llvm::PcodeOpView view;
    view.Address = address;
    view.InstructionSize = instructionSize;
    view.Opcode = opcode;
    view.OpcodeName = notdec::bin2llvm::pcodeOpcodeName(opcode);
    view.Output = std::move(output);
    view.Inputs = std::move(inputs);
    return view;
  };

  // bl 0x2000: Sleigh expands it as "x30 = inst_start + 4; call 0x2000".
  program.Ops.push_back(op(
      0x1000, 4, notdec::bin2llvm::PcodeOpcode::Copy,
      registerVarnode(0x40f0, 8, "x30"), {constVarnode(0x1004, 8)}));
  program.Ops.push_back(op(0x1000, 4, notdec::bin2llvm::PcodeOpcode::Call,
                           std::nullopt, {ramVarnode(0x2000, 8)}));
  // ret: "pc = x30; return [pc]".
  program.Ops.push_back(op(
      0x1004, 4, notdec::bin2llvm::PcodeOpcode::Copy,
      registerVarnode(0x0, 8, "pc"), {registerVarnode(0x40f0, 8, "x30")}));
  program.Ops.push_back(op(0x1004, 4, notdec::bin2llvm::PcodeOpcode::Return,
                           std::nullopt,
                           {registerVarnode(0x0, 8, "pc")}));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = "aarch64_link_register_suppression";
  config.AddressResolver.addInternalFunction(0x2000, "callee");

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;
  llvm::Function *callee = module ? module->getFunction("callee") : nullptr;

  bool hasCall = false;
  if (function != nullptr) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &instruction : block.instructionsWithoutDebug()) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        hasCall |= call != nullptr && call->getCalledFunction() == callee;
      }
    }
  }

  return expect(module != nullptr, errorMessage) &&
         expect(function != nullptr, "AArch64 function is missing") &&
         expect(hasCall, "AArch64 bl did not lower to callee call") &&
         expect(module->getDataLayout().getPointerSize() == 8,
                "AArch64 sp/pc did not infer 64-bit pointers") &&
         expect(!functionUsesGlobal(function, "x30"),
                "AArch64 bl/ret kept synthetic x30 link-register write") &&
         expect(!functionUsesGlobal(function, "pc"),
                "AArch64 ret kept synthetic pc write") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after AArch64 link-register test");
}

// P-Code 移位量 >= 位宽时，Sleigh 语义要求 INT_LEFT/INT_RIGHT 结果为 0，
// INT_SRIGHT 结果为符号位扩展。不能 lower 为超宽 shl/lshr/ashr（LLVM
// poison），否则依赖该值的 store 会被 InstCombine 静默删除。
bool checkOvershiftPcodeCase(notdec::bin2llvm::PcodeOpcode opcode,
                             const char *opcodeName,
                             const char *functionName) {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Registers.push_back({"register", 0x0, 8, "RAX"});
  program.Registers.push_back({"register", 0x30, 8, "RSI"});

  notdec::bin2llvm::PcodeOpView shift;
  shift.Address = 0x1000;
  shift.InstructionSize = 4;
  shift.Opcode = opcode;
  shift.OpcodeName = opcodeName;
  shift.Output = registerVarnode(0x0, 8, "RAX");
  shift.Inputs.push_back(registerVarnode(0x30, 8, "RSI"));
  shift.Inputs.push_back(constVarnode(64, 8));
  program.Ops.push_back(shift);
  program.Ops.push_back(returnOp(0x1004));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = functionName;

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config, errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;
  if (!expect(module != nullptr, errorMessage) ||
      !expect(function != nullptr, "overshift function is missing")) {
    return false;
  }

  llvm::GlobalVariable *raxGlobal = module->getGlobalVariable("RAX");
  llvm::GlobalVariable *rsiGlobal = module->getGlobalVariable("RSI");
  llvm::LoadInst *rsiLoad = nullptr;
  llvm::ConstantInt *storedConstant = nullptr;
  llvm::BinaryOperator *storedAshr = nullptr;
  bool sawRaxStore = false;
  bool hasPoisonShift = false;
  unsigned shiftCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
          load->getPointerOperand()->stripPointerCasts());
      if (global == rsiGlobal) {
        rsiLoad = load;
      }
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
          store->getPointerOperand()->stripPointerCasts());
      if (global == raxGlobal) {
        sawRaxStore = true;
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand())) {
          storedConstant = constant;
        }
        if (auto *binary =
                llvm::dyn_cast<llvm::BinaryOperator>(store->getValueOperand())) {
          storedAshr = binary;
        }
      }
    }
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
    if (binary == nullptr) {
      continue;
    }
    llvm::Instruction::BinaryOps binaryOp = binary->getOpcode();
    if (binaryOp != llvm::Instruction::Shl &&
        binaryOp != llvm::Instruction::LShr &&
        binaryOp != llvm::Instruction::AShr) {
      continue;
    }
    ++shiftCount;
    if (auto *amount =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
      unsigned bitWidth = binary->getType()->getIntegerBitWidth();
      if (amount->getValue().uge(bitWidth)) {
        hasPoisonShift = true;
      }
    }
  }

  const bool isSignedRight = opcode == notdec::bin2llvm::PcodeOpcode::IntSRight;
  bool semanticsOk = false;
  if (isSignedRight) {
    auto *amount = storedAshr != nullptr
                       ? llvm::dyn_cast<llvm::ConstantInt>(
                             storedAshr->getOperand(1))
                       : nullptr;
    semanticsOk =
        storedAshr != nullptr &&
        storedAshr->getOpcode() == llvm::Instruction::AShr &&
        storedAshr->getType()->isIntegerTy(64) && amount != nullptr &&
        amount->getValue() == 63 && rsiLoad != nullptr &&
        storedAshr->getOperand(0) == rsiLoad && shiftCount == 1;
  } else {
    semanticsOk = storedConstant != nullptr &&
                  storedConstant->getValue().isZero() && shiftCount == 0;
  }

  if (!sawRaxStore || !semanticsOk || hasPoisonShift) {
    module->print(llvm::errs(), nullptr);
  }
  return expect(sawRaxStore, "overshift result store to RAX is missing") &&
         expect(!hasPoisonShift,
                "overshift lowered to a poison LLVM shift instruction") &&
         expect(semanticsOk,
                isSignedRight
                    ? "oversize INT_SRIGHT did not lower to ashr(lhs, 63)"
                    : "oversize INT_LEFT/INT_RIGHT did not lower to zero") &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                "module failed verifier after overshift lowering");
}

bool testPcodeOvershiftSemantics() {
  using notdec::bin2llvm::PcodeOpcode;
  return checkOvershiftPcodeCase(PcodeOpcode::IntLeft, "INT_LEFT",
                                 "int_left_overshift") &&
         checkOvershiftPcodeCase(PcodeOpcode::IntRight, "INT_RIGHT",
                                 "int_right_overshift") &&
         checkOvershiftPcodeCase(PcodeOpcode::IntSRight, "INT_SRIGHT",
                                 "int_sright_overshift");
}

bool checkWideConstantOvershiftPcodeCase(
    notdec::bin2llvm::PcodeOpcode opcode, const char *opcodeName,
    const std::string &functionName, uint64_t constantValue) {
  llvm::LLVMContext context;
  notdec::bin2llvm::PcodeProgram program;
  addX64Registers(program);
  program.Registers.push_back({"register", 0x0, 1, "AL"});
  program.Registers.push_back({"register", 0x30, 1, "SIL"});

  notdec::bin2llvm::PcodeOpView shift;
  shift.Address = 0x1000;
  shift.InstructionSize = 4;
  shift.Opcode = opcode;
  shift.OpcodeName = opcodeName;
  shift.Output = registerVarnode(0x0, 1, "AL");
  shift.Inputs.push_back(registerVarnode(0x30, 1, "SIL"));
  shift.Inputs.push_back(constVarnode(constantValue, 4));
  program.Ops.push_back(shift);
  program.Ops.push_back(returnOp(0x1004));

  notdec::bin2llvm::PcodeLoweringConfig config;
  config.EntryFunctionName = functionName;

  std::string errorMessage;
  std::unique_ptr<llvm::Module> module =
      notdec::bin2llvm::buildPcodeModule(context, program, config,
                                         errorMessage);
  llvm::Function *function =
      module ? module->getFunction(config.EntryFunctionName) : nullptr;
  if (!expect(module != nullptr, errorMessage) ||
      !expect(function != nullptr,
              functionName + ": wide overshift function is missing")) {
    return false;
  }

  llvm::GlobalVariable *alGlobal = module->getGlobalVariable("AL");
  llvm::GlobalVariable *silGlobal = module->getGlobalVariable("SIL");
  llvm::LoadInst *silLoad = nullptr;
  llvm::ConstantInt *storedConstant = nullptr;
  llvm::BinaryOperator *storedShift = nullptr;
  bool sawAlStore = false;
  bool hasPoisonShift = false;
  unsigned shiftCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
          load->getPointerOperand()->stripPointerCasts());
      if (global == silGlobal) {
        silLoad = load;
      }
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
          store->getPointerOperand()->stripPointerCasts());
      if (global == alGlobal) {
        sawAlStore = true;
        if (auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand())) {
          storedConstant = constant;
        }
        if (auto *binary =
                llvm::dyn_cast<llvm::BinaryOperator>(store->getValueOperand())) {
          storedShift = binary;
        }
      }
    }
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
    if (binary == nullptr) {
      continue;
    }
    llvm::Instruction::BinaryOps binaryOp = binary->getOpcode();
    if (binaryOp != llvm::Instruction::Shl &&
        binaryOp != llvm::Instruction::LShr &&
        binaryOp != llvm::Instruction::AShr) {
      continue;
    }
    ++shiftCount;
    if (auto *amount =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
      unsigned bitWidth = binary->getType()->getIntegerBitWidth();
      if (amount->getValue().uge(bitWidth)) {
        hasPoisonShift = true;
      }
    }
  }

  const bool isSignedRight =
      opcode == notdec::bin2llvm::PcodeOpcode::IntSRight;
  bool semanticsOk = false;
  if (isSignedRight) {
    auto *amount = storedShift != nullptr
                       ? llvm::dyn_cast<llvm::ConstantInt>(
                             storedShift->getOperand(1))
                       : nullptr;
    semanticsOk =
        storedShift != nullptr &&
        storedShift->getOpcode() == llvm::Instruction::AShr &&
        storedShift->getType()->isIntegerTy(8) && amount != nullptr &&
        amount->getValue() == 7 && silLoad != nullptr &&
        storedShift->getOperand(0) == silLoad && shiftCount == 1;
  } else {
    semanticsOk = storedConstant != nullptr &&
                  storedConstant->getType()->isIntegerTy(8) &&
                  storedConstant->getValue().isZero() && shiftCount == 0;
  }

  if (!sawAlStore || !semanticsOk || hasPoisonShift) {
    module->print(llvm::errs(), nullptr);
  }
  return expect(sawAlStore, functionName + ": AL result store is missing") &&
         expect(!hasPoisonShift,
                functionName + ": wide overshift lowered to a poison shift") &&
         expect(semanticsOk,
                functionName +
                    (isSignedRight
                         ? ": wide INT_SRIGHT did not fold to ashr(lhs, 7)"
                         : ": wide INT_LEFT/INT_RIGHT did not fold to zero")) &&
         expect(!llvm::verifyModule(*module, &llvm::errs()),
                functionName + ": module failed verifier after wide overshift");
}

bool testPcodeWideConstantOvershiftSemantics() {
  using notdec::bin2llvm::PcodeOpcode;
  bool ok = true;
  for (uint64_t amount : {uint64_t{256}, uint64_t{257}}) {
    std::string suffix = std::to_string(amount);
    ok &= checkWideConstantOvershiftPcodeCase(
        PcodeOpcode::IntLeft, "INT_LEFT",
        "int_left_wide_overshift_" + suffix, amount);
    ok &= checkWideConstantOvershiftPcodeCase(
        PcodeOpcode::IntRight, "INT_RIGHT",
        "int_right_wide_overshift_" + suffix, amount);
    ok &= checkWideConstantOvershiftPcodeCase(
        PcodeOpcode::IntSRight, "INT_SRIGHT",
        "int_sright_wide_overshift_" + suffix, amount);
  }
  return ok;
}

} // namespace

int main() {
  bool ok = true;
  ok &= testUnreachablePcodeBlocksAreRemoved();
  ok &= testExternalTailBranchWithoutLocalBlock();
  ok &= testInternalTailBranchWithoutLocalBlock();
  ok &= testInternalConditionalTailBranchWithoutLocalBlock();
  ok &= testNativeBlockRangeIsRequired();
  ok &= testNativeEntryAddressChoosesEntryBlock();
  ok &= testNativeDirectBranchOutsideRangesBecomesTailCall();
  ok &= testNativeDirectBranchCanTargetEmptyBlock();
  ok &= testNativeDirectBranchRequiresSuccessorFact();
  ok &= testNativeRelativeBranchRequiresSuccessorFact();
  ok &= testNativeRelativeBranchRequiresNativeTargetBlock();
  ok &= testNativeEntryAddressCanTargetEmptyBlock();
  ok &= testAllEmptyNativeBlockCanLower();
  ok &= testNativeSuccessorRequiresKnownBlock();
  ok &= testNativeMultipleSuccessorsRequireTerminator();
  ok &= testNativeFallthroughRequiresSuccessorFacts();
  ok &= testEmptyNativeBlockRequiresSuccessorFacts();
  ok &= testNativeConditionalSuccessorsRequireTrueTarget();
  ok &= testNativeConditionalRequiresSuccessorFacts();
  ok &= testNativeRelativeConditionalRequiresNativeTargetBlock();
  ok &= testNativeConditionalOutsideTrueTargetAllowsFalseOnlySuccessor();
  ok &= testNativeInternalConditionalKeepsSkippedPcode();
  ok &= testNativeInternalConditionalTargetOnPaddingUsesBlockSuccessor();
  ok &= testNativeInternalConditionalJoinUsesPhiForPartialUniqueDef();
  ok &= testNativeInternalConditionalRequiresTrueSuccessorFact();
  ok &= testNativeConditionalSuccessorsRejectMultipleFalseTargets();
  ok &= testNativeIndirectBranchCanUseSingleSuccessor();
  ok &= testNativeIndirectBranchRequiresSuccessorFacts();
  ok &= testNativeIndirectBranchWithNoSuccessorsIsUnknownTailCall();
  ok &= testNativeIndirectBranchLowersMultipleSuccessorsAsSwitch();
  ok &= testX64CallSuppressesReturnAddressStackEffect();
  ok &= testX64ReturnSuppressesReturnAddressStackEffect();
  ok &= testNonX64DoesNotSuppressCallStackEffect();
  ok &= testAArch64LinkRegisterCallReturnSuppression();
  ok &= testX86PcThunkCallFoldsToConstantBase();
  ok &= testFunctionAddressConstantBecomesFunctionReference();
  ok &= testPieRawImmediateConstantStaysScalar();
  ok &= testPieLeaConstantSymbolizesInternalFunction();
  ok &= testPieLeaConstantSymbolizesPltStub();
  ok &= testExecRawImmediateSymbolizesNonRuntimeFunctionOnly();
  ok &= testCopyAndGotExternalDataLowerToGlobals();
  ok &= testFunctionPointerMetadataRoundTrip();
  ok &= testFunctionPointerSlotPromotesToDirectCall();
  ok &= testModifiedFunctionPointerSlotIsNotPromoted();
  ok &= testEscapedFunctionPointerSlotIsNotPromoted();
  ok &= testRelroFunctionPointerSlotPromotesDespiteEscape();
  ok &= testDynamicStoreMarksFunctionPointerSlotUnknown();
  ok &= testPartialRegisterWriteUsesPartialWriteHelper();
  ok &= testPartialRegisterReadUsesPartialReadHelper();
  ok &= testX87FildlFoldsToWindowPush();
  ok &= testX87FstpFoldsToWindowPopStore();
  ok &= testX87FldzFoldsToWindowPushConstant();
  ok &= testX87ShallowWindowHasNoLibraryTraffic();
  ok &= testX87DeepWindowSpillsToLibrary();
  ok &= testX87FdivrpSt2FoldsToWindowPeekPoke();
  ok &= testX87FsubrSt3FoldsToWindowPeek();
  ok &= testX87FcomiFoldsToDirectCompare();
  ok &= testX87FucomipFoldsToDirectCompareWithPop();
  ok &= testX87FpremFnstswFoldsToIntrinsicCalls();
  ok &= testX87FnstcwFldcwFoldsToIntrinsicCalls();
  ok &= testX87FstenvFoldsToIntrinsicCall();
  ok &= testX87FldenvFoldsToIntrinsicCall();
  ok &= testX87FabsChsFoldsToDirectUnary();
  ok &= testUniqueSubSliceReadExtractsLowAndHighSlices();
  ok &= testUniqueOverlappingWriteInvalidatesStaleEntry();
  ok &= testUniqueUncoveredReadFallsBackToUnknown();
  ok &= testAArch64CselUniqueJoinProducesPhi();
  ok &= testAArch64CselConstantBranchUniqueJoinProducesPhi();
  ok &= testX87FcmovDeepSlotLowersToPeekSelectWithoutSplit();
  ok &= testX87FcmovWindowSlotAndSelfNoop();
  ok &= testX87MalformedFcmovIsConservativelySkipped();
  ok &= testMaskedRegisterReadNarrowsToNeededBytes();
  ok &= testMaskedRegisterReadKeepsWideUseOnItsOwnRead();
  ok &= testWideOnlyRegisterReadStaysWholeRegister();
  ok &= testStaticMemoryWriteIsLiftedAsStore();
  ok &= testUnknownUserOpGetsNamedPlaceholder();
  ok &= testInvalidInstructionUserOpLowersToTrap();
  ok &= testUnknownUserOpWithoutNamesUsesIndex();
  ok &= testPackssdw128BitLowersToVectorSemantics();
  ok &= testPackssdw64BitLowersToVectorSemantics();
  ok &= testPacksswb128BitLowersToVectorSemantics();
  ok &= testPacksswb64BitLowersToVectorSemantics();
  ok &= testPackssMalformedShapeFallsBackToUnknownUserOp();
  ok &= testPshuflwBroadcastLowWord();
  ok &= testPshuflwReverseLowWords();
  ok &= testPshuflwImm8HighBitsSelectChannels();
  ok &= testPshuflwMalformedShapeFallsBackToUnknownUserOp();
  ok &= testPshuflwNameMismatchFallsBackToUnknownUserOp();
  ok &= testPshufhwReverseHighWords();
  ok &= testPshufhwImm8HighBitsSelectChannels();
  ok &= testPshufhwMalformedShapeFallsBackToUnknownUserOp();
  ok &= testPshufhwNameMismatchFallsBackToUnknownUserOp();
  ok &= testIntraInstructionLoopUniqueBackEdge();
  ok &= testBitScanBsr64ZeroPreservesDestination();
  ok &= testBitScanBsf64ZeroPreservesDestination();
  ok &= testBitScanBsr32X64PreservesHighBitsOnZero();
  ok &= testBitScanBsr64MemorySource();
  ok &= testBitScanBsr16PreservesUpperBits();
  ok &= testPcodeOvershiftSemantics();
  ok &= testPcodeWideConstantOvershiftSemantics();
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
