#include "notdec-bin2llvm/passes/register/NativeInterfacePruning.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"

#include <iostream>

namespace {

bool expect(bool condition, const char *message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
  }
  return condition;
}

bool contains(const std::vector<unsigned> &values, unsigned value) {
  return std::find(values.begin(), values.end(), value) != values.end();
}

} // namespace

// 验证 使用闭包的语义：内部调用实参只在 callee 形参被需要时有用；
// 返回字段按字段裁；pin/vararg 边界；store/间接调用/控制流三类根。
int main() {
  llvm::LLVMContext context;
  llvm::Module module("native-interface-closure-test", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptr = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);

  llvm::Function *sink = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink", module);

  // callee：%a 参与返回，%b 完全没用。
  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64, i64}, false),
      llvm::GlobalValue::InternalLinkage, "callee", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", callee));
  llvm::Value *r = builder.CreateAdd(callee->getArg(0),
                                     llvm::ConstantInt::get(i64, 1), "r");
  builder.CreateRet(r);

  // caller：%p 喂有用形参，%q 喂没用的形参（后者不应进 UsefulValues）。
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64, i64}, false),
      llvm::GlobalValue::InternalLinkage, "caller", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", caller));
  llvm::Value *p = builder.CreateAdd(caller->getArg(0),
                                     llvm::ConstantInt::get(i64, 10), "p");
  llvm::Value *q = builder.CreateAdd(caller->getArg(1),
                                     llvm::ConstantInt::get(i64, 20), "q");
  llvm::Value *c = builder.CreateCall(callee, {p, q});
  builder.CreateCall(sink, {c});
  builder.CreateRetVoid();

  // pair：返回字段 0 被外部 sink 观察，字段 1 死。
  llvm::StructType *pairTy = llvm::StructType::get(context, {i64, i64});
  llvm::Function *pair = llvm::Function::Create(
      llvm::FunctionType::get(pairTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "pair", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", pair));
  llvm::Value *agg = llvm::Constant::getNullValue(pairTy);
  agg = builder.CreateInsertValue(agg, llvm::ConstantInt::get(i64, 1), {0});
  agg = builder.CreateInsertValue(agg, llvm::ConstantInt::get(i64, 2), {1});
  builder.CreateRet(agg);
  llvm::Function *pairUser = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "pair_user", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", pairUser));
  llvm::Value *pv = builder.CreateCall(pair, {});
  llvm::Value *f0 = builder.CreateExtractValue(pv, {0}, "f0");
  builder.CreateCall(sink, {f0});
  builder.CreateRetVoid();

  // pin：外部可见定义，接口全部保留。
  llvm::Function *ext = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "ext", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", ext));
  builder.CreateRet(ext->getArg(0));

  // vararg：固定形参不动，返回字段可裁。
  llvm::Function *var = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, true),
      llvm::GlobalValue::InternalLinkage, "var", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", var));
  builder.CreateRet(var->getArg(0));

  // store 根：写全局的值有用。
  auto *global = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage,
      llvm::ConstantInt::get(i64, 0), "global");
  llvm::Function *st = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::InternalLinkage, "st", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", st));
  builder.CreateStore(st->getArg(0), global);
  builder.CreateRetVoid();

  // 间接调用根：实参和 callee 指针都有用。
  llvm::Function *ind = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64, ptr}, false),
      llvm::GlobalValue::InternalLinkage, "ind", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", ind));
  llvm::CallInst *indCall = builder.CreateCall(
      llvm::FunctionType::get(voidTy, {i64}, false), ind->getArg(1),
      {ind->getArg(0)});
  (void)indCall;
  builder.CreateRetVoid();

  // 控制流根：分支条件有用。
  llvm::Function *br = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::InternalLinkage, "br", module);
  llvm::BasicBlock *brEntry = llvm::BasicBlock::Create(context, "entry", br);
  builder.SetInsertPoint(brEntry);
  llvm::Value *cond = builder.CreateICmpNE(br->getArg(0),
                                           llvm::ConstantInt::get(i64, 0));
  llvm::BasicBlock *yes = llvm::BasicBlock::Create(context, "yes", br);
  llvm::BasicBlock *no = llvm::BasicBlock::Create(context, "no", br);
  builder.CreateCondBr(cond, yes, no);
  builder.SetInsertPoint(yes);
  builder.CreateRetVoid();
  builder.SetInsertPoint(no);
  builder.CreateRetVoid();

  // 本地未逃逸 alloca 偏移敏感：偏移 0 被读，偏移 8 没人读。
  llvm::Function *frameSlots = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64, i64}, false),
      llvm::GlobalValue::InternalLinkage, "frame_slots", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", frameSlots));
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 16), nullptr,
      "frame");
  llvm::Value *slot0 = builder.CreateConstInBoundsGEP1_64(
      llvm::Type::getInt8Ty(context), frame, 0);
  llvm::Value *slot8 = builder.CreateConstInBoundsGEP1_64(
      llvm::Type::getInt8Ty(context), frame, 8);
  builder.CreateStore(frameSlots->getArg(0), slot0);
  builder.CreateStore(frameSlots->getArg(1), slot8);
  llvm::Value *loaded0 = builder.CreateLoad(i64, slot0);
  builder.CreateStore(loaded0, global);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeInterfacePruningOptions options;
  notdec::bin2llvm::NativeInterfacePruningResult result =
      notdec::bin2llvm::analyzeNativeInterface(module, options);

  bool ok = true;
  ok &= expect(result.KeptParams["callee"] == std::vector<unsigned>{0},
               "callee should keep only param 0");
  ok &= expect(contains(result.UnusedParams["callee"], 1),
               "callee param 1 should be unused");
  ok &= expect(result.KeptParams["caller"] == std::vector<unsigned>{0},
               "caller should keep only param 0");
  ok &= expect(result.UsefulValues.count(p) != 0,
               "used call argument producer should be useful");
  ok &= expect(result.UsefulValues.count(q) == 0,
               "unused call argument producer should be dead");
  ok &= expect(result.KeptReturns["pair"] == std::vector<unsigned>{0},
               "pair should keep only return field 0");
  ok &= expect(contains(result.DroppedReturns["pair"], 1),
               "pair return field 1 should be dropped");
  ok &= expect(result.KeptParams["ext"] == std::vector<unsigned>{0},
               "pinned function keeps its params");
  ok &= expect(result.KeptReturns["ext"] == std::vector<unsigned>{0},
               "pinned function keeps its returns");
  ok &= expect(result.KeptParams["var"] == std::vector<unsigned>{0},
               "vararg keeps fixed params");
  ok &= expect(result.KeptReturns["var"].empty(),
               "vararg return field is still prunable");
  ok &= expect(result.KeptParams["st"] == std::vector<unsigned>{0},
               "store value is a root");
  ok &= expect(result.KeptParams["ind"] ==
                   (std::vector<unsigned>{0, 1}),
               "indirect call args and callee are roots");
  ok &= expect(result.KeptParams["br"] == std::vector<unsigned>{0},
               "branch condition is a root");
  ok &= expect(result.KeptParams["frame_slots"] == std::vector<unsigned>{0},
               "alloca offset-sensitive store should keep only slot 0 param");
  ok &= expect(contains(result.UnusedParams["frame_slots"], 1),
               "alloca offset-sensitive store should drop unread slot 8 param");
  if (!ok) {
    return 1;
  }
  std::cout << "native-interface-closure-test: OK\n";
  return 0;
}
