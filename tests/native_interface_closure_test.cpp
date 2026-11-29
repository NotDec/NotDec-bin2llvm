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

  // 模拟"寄存器读"的全局值：被 push 保存进栈帧，之后只被搬来搬去。
  auto *savedReg = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage,
      llvm::ConstantInt::get(i64, 0), "saved_reg");
  auto *savedReg2 = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage,
      llvm::ConstantInt::get(i64, 0), "saved_reg2");
  auto *savedReg3 = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage,
      llvm::ConstantInt::get(i64, 0), "saved_reg3");
  llvm::Function *keep = llvm::cast<llvm::Function>(
      module.getOrInsertFunction("notdec.register.native_frame.keep",
                                 llvm::FunctionType::get(voidTy, {ptr}, false))
          .getCallee());
  llvm::Function *consumeI64 = llvm::cast<llvm::Function>(
      module.getOrInsertFunction("consume_i64",
                                 llvm::FunctionType::get(voidTy, {i64}, false))
          .getCallee());
  llvm::Function *unknownI64 = llvm::cast<llvm::Function>(
      module.getOrInsertFunction("notdec.unknown.i64",
                                 llvm::FunctionType::get(i64, {}, false))
          .getCallee());
  auto allocaBytes = [&](llvm::IRBuilder<> &b, uint64_t size,
                         const char *name) {
    return b.CreateAlloca(
        llvm::ArrayType::get(llvm::Type::getInt8Ty(context), size), nullptr,
        name);
  };
  auto slotAt = [&](llvm::IRBuilder<> &b, llvm::AllocaInst *storage,
                    uint64_t offset) {
    return b.CreateConstInBoundsGEP1_64(llvm::Type::getInt8Ty(context),
                                        storage, offset);
  };

  // 用例 A：纯尾调用内联留下的 push/pop 链。帧地址没有离开函数，只有一个
  // keep 占位标记 —— 只有 offset 12 那个槽真的被读，其余（mov 转存的)槽
  // 全都没有读者，整条链都应该不进使用闭包。
  llvm::Function *frameChain = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::InternalLinkage, "frame_keep_chain", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", frameChain));
  llvm::AllocaInst *chainFrame = allocaBytes(builder, 72, "chain_frame");
  builder.CreateCall(keep, {chainFrame});
  llvm::Value *chain12 = slotAt(builder, chainFrame, 12);
  llvm::Value *chain24 = slotAt(builder, chainFrame, 24);
  llvm::Value *chain32 = slotAt(builder, chainFrame, 32);
  llvm::Value *chain40 = slotAt(builder, chainFrame, 40);
  llvm::Value *chain48 = slotAt(builder, chainFrame, 48);
  llvm::Value *chain64 = slotAt(builder, chainFrame, 64);
  llvm::Value *saved = builder.CreateLoad(i64, savedReg, "callee_saved");
  builder.CreateStore(frameChain->getArg(0), chain12);
  builder.CreateStore(saved, chain24);
  builder.CreateStore(saved, chain32);
  builder.CreateStore(saved, chain40);
  builder.CreateStore(saved, chain48);
  // 尾调用目标入 CFG 后的"先 pop 再错位 push"：全部没有一个读者。
  llvm::Value *pop24 = builder.CreateLoad(i64, chain24, "pop24");
  llvm::Value *pop32 = builder.CreateLoad(i64, chain32, "pop32");
  llvm::Value *pop40 = builder.CreateLoad(i64, chain40, "pop40");
  llvm::Value *pop48 = builder.CreateLoad(i64, chain48, "pop48");
  builder.CreateStore(pop48, chain64);
  builder.CreateStore(pop40, chain48);
  builder.CreateStore(pop32, chain40);
  builder.CreateStore(pop24, chain32);
  // offset 12 是真实局部变量：读出来喂外部 sink。
  llvm::Value *live12 = builder.CreateLoad(i64, chain12, "live12");
  builder.CreateStore(live12, global);
  builder.CreateRetVoid();

  // 用例 B：帧地址真的逃逸（ptrtoint 传出去）—— store 必须仍是 sink。
  llvm::Function *frameEscapes = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "frame_escapes", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", frameEscapes));
  llvm::AllocaInst *escapeFrame = allocaBytes(builder, 16, "escape_frame");
  builder.CreateCall(keep, {escapeFrame});
  llvm::Value *escapeSlot = slotAt(builder, escapeFrame, 0);
  llvm::Value *escapeSaved =
      builder.CreateLoad(i64, savedReg2, "escape_saved");
  builder.CreateStore(escapeSaved, escapeSlot);
  builder.CreateCall(
      consumeI64,
      {builder.CreatePtrToInt(escapeFrame, i64, "frame_address")});
  builder.CreateRetVoid();

  // 用例 C：函数里有来源不明的指针（notdec.unknown）—— 保守把 keep 当逃逸。
  llvm::Function *frameOpaque = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "frame_opaque", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", frameOpaque));
  llvm::AllocaInst *opaqueFrame = allocaBytes(builder, 16, "opaque_frame");
  builder.CreateCall(keep, {opaqueFrame});
  llvm::Value *opaqueSlot = slotAt(builder, opaqueFrame, 0);
  llvm::Value *opaqueSaved =
      builder.CreateLoad(i64, savedReg3, "opaque_saved");
  builder.CreateStore(opaqueSaved, opaqueSlot);
  llvm::Value *opaqueValue = builder.CreateCall(unknownI64, {});
  llvm::Value *opaquePointer = builder.CreateIntToPtr(opaqueValue, ptr);
  builder.CreateCall(
      consumeI64, {builder.CreateLoad(i64, opaquePointer, "opaque_read")});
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
  // 用例 A：keep 只是保护标记，帧没有逃逸时死 push/pop 链整条不进闭包。
  ok &= expect(result.UsefulValues.count(saved) == 0,
               "frame_keep_chain: dead push value should not be useful");
  ok &= expect(result.UsefulValues.count(pop24) == 0 &&
                   result.UsefulValues.count(pop32) == 0 &&
                   result.UsefulValues.count(pop40) == 0 &&
                   result.UsefulValues.count(pop48) == 0,
               "frame_keep_chain: rotated pop values should not be useful");
  ok &= expect(result.UsefulValues.count(chain64) == 0,
               "frame_keep_chain: store to unread slot should not be useful");
  ok &= expect(result.UsefulValues.count(live12) != 0,
               "frame_keep_chain: live slot read stays useful");
  ok &= expect(result.KeptParams["frame_keep_chain"] ==
                   std::vector<unsigned>{0},
               "frame_keep_chain: only the live slot argument survives");
  // 用例 B：ptrtoint 把帧地址传出去，store 仍是可观察 sink。
  ok &= expect(result.UsefulValues.count(escapeSaved) != 0,
               "frame_escapes: escaping frame keeps its stores");
  ok &= expect(result.KeptParams["frame_escapes"].empty(),
               "frame_escapes: kept param set is unaffected");
  // 用例 C：notdec.unknown 指针可能别名本帧，keep 仍按逃逸处理。
  ok &= expect(result.UsefulValues.count(opaqueSaved) != 0,
               "frame_opaque: opaque pointer keeps the frame conservative");
  if (!ok) {
    return 1;
  }
  std::cout << "native-interface-closure-test: OK\n";
  return 0;
}
