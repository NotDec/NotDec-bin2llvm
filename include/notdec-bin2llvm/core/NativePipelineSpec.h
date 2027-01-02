#pragma once

#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/JSON.h"

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace llvm {
class CallBase;
class Module;
class raw_ostream;
} // namespace llvm

namespace notdec::bin2llvm {

// --- 函数选择器 -------------------------------------------------------------
//
// JSON 里多个字段同时出现表示 AND；空选择器非法（由解析器拒绝）。匹配按最终
// LLVM 函数名进行，`symbol` / `address` 只是 binary 输入下的等价入口。
struct NativeFunctionSelector {
  std::optional<std::string> Name;
  std::optional<std::string> Glob;
  std::optional<std::string> Symbol;
  std::optional<uint64_t> Address;
  // 匹配不到任何函数时降级为 warning，而不是报错。
  bool Optional = false;

  bool empty() const {
    return !Name && !Glob && !Symbol && !Address;
  }
};

// IR 函数与二进制事实的对应关系（binary 输入时由 tool 填充）。选择器里的
// symbol / address 通过它解析；.ll 输入只有 name/glob 可用。
struct NativeFunctionIdentity {
  std::string Name;
  std::string Symbol;
  uint64_t Address = 0;
};

// 函数级属性声明，全部 optional：没写的保持原样。
struct NativeFunctionAttributes {
  std::optional<bool> NoReturn;
  std::optional<bool> NoUnwind;
  std::optional<bool> WillReturn;
  std::optional<bool> NoInline;
  std::optional<bool> AlwaysInline;
  std::optional<bool> Cold;
  // none | read | write | readwrite | argmem | inaccessiblemem
  std::optional<std::string> Memory;

  bool empty() const {
    return !NoReturn && !NoUnwind && !WillReturn && !NoInline &&
           !AlwaysInline && !Cold && !Memory;
  }
};

struct NativeFunctionConfig {
  NativeFunctionSelector Select;
  bool Pin = false;
  NativeFunctionAttributes Attributes;
  // 可选：强制这批函数的调用约定。external = 参数/返回只用外部 ABI 寄存器
  // （不再假设 R8/R9/R10/R11 等也能当返回通道）；internal = 允许自定义约定。
  enum class Abi { Unset, External, Internal };
  Abi AbiConvention = Abi::Unset;
  // 可选：直接钉死输入/输出寄存器，跳过寄存器 SSA 的形状推断。
  std::optional<NativeSignaturePin> Signature;
  // 可选：声明级 preserved 寄存器槽（仅允许声明 isDeclaration()）。
  std::optional<std::vector<NativeRegisterSlotSpec>> Preserves;
};

// --- 各 stage 的 options ----------------------------------------------------

struct NativeIROverrideOptions {
  // 配置文件里写的原始路径，用于错误信息和 --print-config 回写。
  std::string File;
  // 解析后的绝对路径与内容 sha256（load 阶段填充）。
  std::string ResolvedFile;
  std::string Sha256;
  std::vector<NativeFunctionSelector> Select;
  std::string Entry;
  // 默认允许导入 override 文件里的新声明/定义（helper、libc 声明等）；
  // 置 false 时要求所有符号在目标 module 里已存在。
  bool AllowUndefined = true;
  bool StripDebug = true;
  bool AttributesFromOverride = false;
};

// stack frame rewrite（见 passes/stack/NativeStackFrame.h）：phase 0 帧指针
// 折叠、phase 1 pad slot 识别/改写、phase 2 native frame 改写。单独成 stage
// 是为了能从 `--config` 只跑这一段：给 IR 输入一份只含 `stack-frame-rewrite`
// 的 pipeline，就是一个秒级的判据调试入口。
struct NativeStackFrameRewriteConfig {
  // 只控制 pad 子功能：true 时补位 push/pop 一起改写；false 只统计。
  // frame rewrite 本身（FP 折叠 + native frame 改写）总是执行。
  bool RewritePads = true;
  bool UnknownExternalCallee = false;
};

struct NativeInstCombineOptions {
  bool EarlyCSE = false;
  // BDCE（Bit-Tracking DCE）：按"被杀死的位"删指令。native 侧的
  // notdec.reg.insert/extract 展开成 zext/shl/and/or 之后，高段只有死位参与，
  // InstCombine 局部看不到跨多层的死位，必须靠 BDCE 的位级 DCE 才能切掉。
  bool Bdce = false;
  std::vector<NativeFunctionSelector> Exclude;
};

// 函数内局部 Range SSA（Phase 1）。
struct NativeLocalRegisterSSAConfig {
  bool EnableVarArgRecovery = true;
  bool PrintSummary = false;
  // Phase 1 callsite evidence: when true, disable the heuristic "local
  // definition consumed only by a dominating branch guard" (B2).  The
  // dead-zero PHI proof (B1) is path-constant and stays enabled.
  bool Sound = false;
  // 兼容历史 JSON 配置字段，现行分析路径忽略它。
  bool UseLiveOutFacts = false;
  bool StandardSimplification = true;
  // 原始路径 + 解析后的绝对路径与内容 sha256（load 阶段填充）。
  std::string ExternalPrototypes;
  std::string ResolvedExternalPrototypes;
  std::string ExternalPrototypesSha256;
  std::vector<std::string> IgnoredRegisters;
};

// Phase 2：边界 IR 上的纯只读跨函数 demanded/liveness 分析。
struct NativeRegisterDemandConfig {
  bool PrintSummary = false;
  bool Sound = false;
  std::string ExternalPrototypes;
  std::string ResolvedExternalPrototypes;
  std::string ExternalPrototypesSha256;
  std::vector<std::string> IgnoredRegisters;
};

// Phase 3：用需求结果延后重建接口并替换边界节点。
struct NativeRegisterInterfaceRewriteConfig {
  bool PrintSummary = false;
  bool Sound = false;
  bool DryRun = false;
  // 兼容旧字段名；ResolvedExternalPrototypes 是解析后的绝对路径。
  std::string ExternalPrototypesJsonPath;
  std::string ResolvedExternalPrototypes;
  std::string ExternalPrototypesSha256;
  std::vector<std::string> IgnoredRegisters;
};

struct NativeFinalCleanupOptions {
  enum class GlobalDceMode { Auto, Enabled, Disabled };
  GlobalDceMode GlobalDce = GlobalDceMode::Auto;
  bool PreserveAddressTaken = true;
};

// Late immutable .rodata materialization (after register interface rewrite,
// before final cleanup).
struct NativeRodataMaterializeConfig {
  bool Enable = true;
  bool MaterializeStrings = true;
  bool MaterializeDirectData = true;
  bool MaterializeVTables = true;
};

// Recover direct index-based switches from jump-table load switches using the
// immutable .rodata table bytes (runs right before rodata-materialize).
struct NativeJumpTableSwitchIndexConfig {
  bool Enable = true;
};

enum class NativeStageKind {
  InstCombine,
  StackFrameRewrite,
  LocalRegisterSSA,
  RegisterDemandAnalysis,
  RegisterInterfaceRewrite,
  FunctionPointerPromotion,
  PostRewritePeephole,
  IROverride,
  JumpTableSwitchIndex,
  RodataMaterialize,
  FinalCleanup,
  EraseDeadHelpers,
};

// 一个 stage 的完整类型化描述。所有 kind 的 options 平铺在这里：数量固定、
// 每个 stage 只用其中一组，换取 C++17 下无需 variant/type-erasure 的简单性。
struct NativeStageConfig {
  NativeStageKind Kind = NativeStageKind::InstCombine;
  // 配置里写的名字，用于诊断和 dump 文件名。
  std::string Name;
  NativeInstCombineOptions InstCombine;
  NativeStackFrameRewriteConfig StackFrameRewrite;
  NativeLocalRegisterSSAConfig LocalRegisterSSA;
  NativeRegisterDemandConfig RegisterDemand;
  NativeRegisterInterfaceRewriteConfig RegisterInterfaceRewrite;
  NativeIROverrideOptions IROverride;
  NativeJumpTableSwitchIndexConfig JumpTableSwitchIndex;
  NativeRodataMaterializeConfig RodataMaterialize;
  NativeFinalCleanupOptions FinalCleanup;
};

enum class NativePipelineInput { Binary, IR };

struct NativeConfig {
  unsigned SchemaVersion = 1;
  // 配置文件绝对路径；默认配置为空。
  std::string SourcePath;
  // 相对路径的解析基准，始终是绝对路径。
  std::string RootPath;
  std::vector<NativeStageConfig> Pipeline;
  std::vector<NativeFunctionConfig> Functions;
  // --config 顶层或 --semantic-hints 合并进来的内联外部原型。
  std::optional<NativeExternalPrototypeMap> InlineExternalPrototypes;
  // 顶层 external_prototypes 从文件加载的原型：(绝对路径, sha256)，
  // 按加载顺序记录，供 manifest / !notdec.config 去重登记。
  std::vector<std::pair<std::string, std::string>> ExternalPrototypeFiles;
  // 逐调用点语义覆盖。
  std::vector<NativeCallsiteHint> Callsites;
};

// 默认 pipeline（与重构前的硬编码序列一致）。binary 输入包含
// function-pointer-promotion，.ll 输入不包含。
NativeConfig defaultNativeConfig(NativePipelineInput Input);

// 解析并校验配置文件。成功时所有外部文件路径都已解析为绝对路径、算好 sha256。
// 失败时 Error 带 JSON 指针，例如
// "pipeline[1].options.residue_removal: expected bool, got string"。
std::optional<NativeConfig> loadNativeConfig(llvm::StringRef Path,
                                             NativePipelineInput Input,
                                             std::string &Error);

// 读取独立的语义提示 JSON（顶层可含 external_prototypes/functions/callsites，
// 均可选），并合并进 Config：
//   - external_prototypes 可以是内联映射对象、原型文件路径字符串，或由路径
//     字符串/内联对象组成的有序数组（从左到右按符号覆盖）；
//   - functions 与 --config 的 functions[] 同 schema（支持 "name" 简写）；
//   - callsites 追加到 Config.Callsites。
// 相对路径按提示文件所在目录解析。成功返回 true；失败时 Error 带 JSON 路径。
bool loadNativeSemanticHintsIntoConfig(llvm::StringRef Path,
                                       NativeConfig &Config,
                                       std::string &Error);

// 加载一份外部原型文件并合并进 Config.InlineExternalPrototypes，同时把
// (绝对路径, sha256) 登记到 Config.ExternalPrototypeFiles。成功返回 true。
bool loadNativeExternalPrototypesFileIntoConfig(llvm::StringRef Path,
                                                NativeConfig &Config,
                                                std::string &Error);

// 调用点语义提示的确定性匹配（精确块内 → func_occurrence 跨 stage 锚定 →
// 无 block 全函数 occurrence → 单调用点唯一回退）。
const NativeCallsiteHint *findNativeCallsiteHint(
    const llvm::CallBase &call, llvm::ArrayRef<NativeCallsiteHint> hints);

// 扫描模块内全部调用点，对未命中且 isRelevant(hint) 为真的提示输出 warning。
void warnUnmatchedNativeCallsiteHints(
    llvm::Module &module, llvm::ArrayRef<NativeCallsiteHint> hints,
    llvm::function_ref<bool(const NativeCallsiteHint &)> isRelevant);

// 解析内存里的配置文本（单测用）。ConfigPath 只用于定位相对路径的基准目录
// 和错误信息，不需要真实存在。
std::optional<NativeConfig> parseNativeConfig(llvm::StringRef Text,
                                              llvm::StringRef ConfigPath,
                                              NativePipelineInput Input,
                                              std::string &Error);

// 打印规范化 JSON（所有字段都写全，可直接回灌给 --config）。
void printNativeConfig(const NativeConfig &Config, llvm::raw_ostream &OS);

// --- stage 注册表 -----------------------------------------------------------

struct NativeStageDescriptor {
  llvm::StringRef Name;
  NativeStageKind Kind;
  bool Repeatable = false;
  bool Filterable = false;
  // 只解析 options 对象，不改 module。校验失败时 Error 带 JSON 指针。
  bool (*ParseOptions)(const llvm::json::Object &Options,
                       llvm::StringRef Path, NativeStageConfig &Stage,
                       std::string &Error);
};

llvm::ArrayRef<NativeStageDescriptor> nativeStageDescriptors();

const NativeStageDescriptor *findNativeStageDescriptor(llvm::StringRef Name);

const NativeStageDescriptor *findNativeStageDescriptor(NativeStageKind Kind);

// 把某个 kind 的默认 options 打印成 JSON 对象（--list-stages 用）。
llvm::json::Object nativeStageOptionsToJson(const NativeStageConfig &Stage);

// 打印某个 stage 的 options（--print-config 用，字段顺序固定）。
void printNativeStageOptions(const NativeStageConfig &Stage,
                             llvm::raw_ostream &OS);

// 规范化配置的 sha256（对 printNativeConfig 的输出取哈希）。
std::string nativeConfigSha256(const NativeConfig &Config);

// 来源清单：{schema_version, sha256, files: [{role, path, sha256}]}。
llvm::json::Object nativeConfigManifest(const NativeConfig &Config);

// 把配置来源挂到 module 的 !notdec.config 上。默认配置（SourcePath 为空）
// 不挂，保证不带 --config 的产物与以前一致。
void attachNativeConfigMetadata(llvm::Module &Module,
                                const NativeConfig &Config);

// --- 选择器匹配 -------------------------------------------------------------

// 多个字段同时出现视为 AND。Identity 为 nullptr 时 symbol/address 条件不匹配。
bool nativeSelectorMatches(const NativeFunctionSelector &Selector,
                           llvm::StringRef FunctionName,
                           const NativeFunctionIdentity *Identity);

// 把选择器解析成 Module 里的函数名集合。IncludeDeclarations 为 false 时只匹配
// 有函数体的定义。任一必需选择器匹配为空时返回 false（Optional 选择器只告警）。
bool resolveNativeFunctionSelectors(
    llvm::Module &Module, llvm::ArrayRef<NativeFunctionIdentity> Identities,
    llvm::ArrayRef<NativeFunctionSelector> Selectors, llvm::StringRef Path,
    bool IncludeDeclarations, std::set<std::string> &Out, std::string &Error);

} // namespace notdec::bin2llvm
