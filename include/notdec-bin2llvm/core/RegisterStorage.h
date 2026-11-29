#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace llvm {
class IRBuilderBase;
class LLVMContext;
class MDNode;
class Module;
class Value;
class GlobalVariable;
} // namespace llvm

namespace notdec::bin2llvm {

struct RegisterInfo {
  std::string Space;
  uint64_t Offset = 0;
  uint32_t Size = 0;
  std::string Name;
};

struct RegisterAccess {
  std::string Space;
  uint64_t Offset = 0;
  uint32_t Size = 0;
  std::optional<std::string> Name;
};

// Registers share the same p-code address space and can overlap.  This storage
// first groups overlapping register ranges into one backing global, then lowers
// smaller register accesses as bit slices of that global.  This keeps RAX/EAX/AX
// style accesses tied to one state object instead of creating unrelated values.
class RegisterStorage {
public:
  RegisterStorage(llvm::LLVMContext &context, llvm::Module &module,
                  std::vector<RegisterInfo> registers, bool isBigEndian);

  bool hasRegister(const RegisterAccess &access) const;
  // `forwarded`（可选）在命中"本块内写过的位段值"时置 true：这次访问没有发
  // load / partial_read，值直接来自早先的一次寄存器写。p-code 的寄存器是可变的
  // 存储位置，Sleigh 常在同一条指令里"写完再用目的 varnode 算 flag"；不做前向时
  // 每次读回都会落成一条 global 读，与原始汇编语义无关。
  llvm::Value *read(llvm::IRBuilderBase &builder, const RegisterAccess &access,
                    bool *forwarded = nullptr);
  void write(llvm::IRBuilderBase &builder, const RegisterAccess &access,
             llvm::Value *value, bool isFloatWrite = false);
  // 换块 / 遇到调用时清空"按位区间的寄存器值"。表里只存本块内写过的值，
  // 不做跨块、不做跨调用的前向。
  void clearCachedRanges();
  // 关掉前向表（lift 主循环之后的窄化 pass 用）：那里绕过 PcodeLowerer 的
  // 换块检查、在任意已有指令位置插入读，跨块前向会生出不支配的 use。
  void setRangeCacheEnabled(bool enabled);

private:
  struct RegisterUnit {
    std::string Space;
    uint64_t Offset = 0;
    uint32_t Size = 0;
    std::string Name;
    llvm::GlobalVariable *Global = nullptr;
    // 访问元数据只依赖这个 unit（名字/空间/偏移/大小），但 lift 对每条 load/store
    // 都会重建 5 个字符串 + MDString/MDNode。这里按 unit 缓存同一个（uniqued）节点。
    llvm::MDNode *AccessMetadata = nullptr;
  };

  RegisterUnit *unitFor(const RegisterAccess &access);
  const RegisterUnit *unitFor(const RegisterAccess &access) const;
  llvm::GlobalVariable *globalFor(RegisterUnit &unit);
  uint64_t bitOffset(const RegisterUnit &unit,
                     const RegisterAccess &access) const;
  void addAccessMetadata(llvm::Value *instruction, RegisterUnit &unit,
                         const RegisterAccess &access, bool isFloatWrite);

  // 寄存器值前向：按（global, 位偏移, 位宽）记住本块内写过的值，读命中就
  // 直接返回，只有未覆盖的位才回落 load / partial_read。
  struct CachedRange {
    uint64_t BitOffset = 0;
    unsigned BitWidth = 0;
    llvm::Value *Value = nullptr;
  };
  // 只对普通数据寄存器做前向。RSP/RBP 有专门的栈/帧指针分析（它们依赖
  // `load @RSP` / `load @RBP` 的形态），x87 窗口和段基址有各自的特判。
  static bool shouldCacheRange(const RegisterUnit &unit);
  llvm::Value *lookupCachedRange(llvm::IRBuilderBase &builder,
                                 llvm::GlobalVariable *global,
                                 uint64_t bitOffset, unsigned bitWidth);
  void recordCachedRange(llvm::GlobalVariable *global, uint64_t bitOffset,
                         unsigned bitWidth, llvm::Value *value);

  llvm::LLVMContext &Context;
  llvm::Module &Module;
  std::vector<RegisterUnit> Units;
  std::map<llvm::GlobalVariable *, std::vector<CachedRange>> CachedRanges;
  bool RangeCacheEnabled = true;
  llvm::MDNode *FloatWriteMetadata = nullptr;
  bool IsBigEndian = false;
};

} // namespace notdec::bin2llvm
