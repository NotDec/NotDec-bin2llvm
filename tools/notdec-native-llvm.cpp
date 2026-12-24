#include "SleighBytes.h"
#include "notdec-bin2llvm/elf/LiefElfLoadImage.h"
#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/discovery/NativeAnalysis.h"
#include "notdec-bin2llvm/passes/function-pointer/NativeFunctionPointerPromotion.h"
#include "notdec-bin2llvm/elf/NativeRelocationMetadata.h"
#include "notdec-bin2llvm/core/PcodeToLLVM.h"
#include "notdec-bin2llvm/core/SleighLift.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterFinalCleanup.h"
#include "notdec-bin2llvm/passes/register/NativeInterfacePruning.h"
#include "notdec-bin2llvm/passes/register/RegisterReadProvenance.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterPostRewritePeephole.h"
#include <chrono>
#include <iomanip>

#include "llvm/Support/Format.h"

#include "notdec-bin2llvm/core/NativePipeline.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterElimination.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/EarlyCSE.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"

#include <LIEF/ELF/Binary.hpp>
#include <LIEF/ELF/Parser.hpp>
#include <LIEF/PE/Binary.hpp>
#include <LIEF/PE/Parser.hpp>

#include <algorithm>
#include <cstdint>
#include <exception>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

#ifndef NOTDEC_BIN2LLVM_DEFAULT_GHIDRA_SOURCE_DIR
#define NOTDEC_BIN2LLVM_DEFAULT_GHIDRA_SOURCE_DIR "/sn640/ghidra"
#endif

struct CliOptions {
  std::string ElfPath;
  notdec::bin2llvm::SleighSpecOptions SpecOptions;
  uint64_t Address = 0;
  uint64_t Length = 0;
  std::optional<uint64_t> FunctionEntry;
  std::string FunctionName;
  std::vector<std::pair<uint64_t, uint64_t>> FunctionBlockRanges;
  std::unordered_map<uint64_t, std::vector<uint64_t>>
      FunctionBlockSuccessors;
  bool AllConfirmed = false;
  std::string OutputPath;
  std::string SummaryJsonPath;
  std::string RegisterSSAWarningPath;
  // 机器可读的指标输出（unknown/ABI 未定义位/寄存器读/poison/规模/verify）。
  std::string MetricsJsonPath;
  // 改变 module 的配置全部走 --config；CLI 只负责输入、输出、诊断。
  std::string ConfigPath;
  // 外部函数原型 JSON（与 pipeline 里 register-elimination 的
  // external_prototypes 是同一个键/同一套 schema）。命令行给的路径覆盖配置里
  // 的那一项，便于交互式迭代：只改这个文件重跑，不用维护整份 pipeline JSON。
  std::string ExternalPrototypesPath;
  // 轻量语义提示 JSON：顶层 external_prototypes/functions/callsites 均可选，
  // 合并进配置，不需要复制整份 pipeline JSON。
  std::string SemanticHintsPath;
  bool HasPrintConfig = false;
  std::string PrintConfigPath;
  bool ListStages = false;
  std::string DumpStagesDir;
  // 快照写成 bitcode（.bc）：增量迭代时作为下一轮的输入，解析快得多。
  bool DumpStageBitcode = false;
  // 从配置 pipeline 的某个 stage 开始跑（跳过它之前的 stage）。配合
  // --dump-stages 的快照使用：lift 一次，之后改外部原型只重跑 RE + 下游。
  std::string StartStage;
  std::string ManifestPath;
  notdec::bin2llvm::NativeDecodeMode DecodeMode =
      notdec::bin2llvm::NativeDecodeMode::Gtirb;
  notdec::bin2llvm::NativeSleighDecodeOptions DecodeOptions;
  notdec::bin2llvm::NativeGtirbDecodeOptions GtirbOptions;
  notdec::bin2llvm::PcodeMemoryModel MemoryModel =
      notdec::bin2llvm::PcodeMemoryModel::IntToPtr;
  bool PrintRegisterSSASummary = false;
  bool SkipRuntimeFunctions = false;
  // 独立只读模式：不跑 pipeline，只审计输入 .ll/.bc 里的残留寄存器读。
  bool RegisterReadAudit = false;
  // 只读：打印 使用闭包（kept params/returns、useful 值统计）。
  bool InterfaceClosure = false;
  // 在 IR 输入上直接跑闭包 + 函数体重建，输出到 -o（调试/迭代用）。
  bool MaterializeInterfaces = false;
  // 可选的单条链追踪："FN:VAL" 或 "FN@line"。
  std::string RegisterReadTrace;
};

bool isSharedLibrary(const LIEF::ELF::Binary &binary) {
  return binary.header().file_type() == LIEF::ELF::Header::FILE_TYPE::DYN &&
         !binary.is_pie();
}

llvm::GlobalValue::LinkageTypes
nativeFunctionLinkage(const notdec::bin2llvm::NativeProgramState &state,
                      const notdec::bin2llvm::NativeFunction &function) {
  const notdec::bin2llvm::NativeLinkedImage &image = state.linkedImage();
  if (image.format() == notdec::bin2llvm::NativeBinaryFormat::Pe) {
    if (image.binaryKind() == notdec::bin2llvm::NativeBinaryKind::SharedLibrary) {
      return function.IsExternallyVisible ? llvm::GlobalValue::ExternalLinkage
                                          : llvm::GlobalValue::InternalLinkage;
    }
    const uint64_t entryPoint = image.startupHooks().EntryPoint;
    if (function.Name == "main" || function.IsExternallyVisible ||
        (entryPoint != 0 && function.Entry == entryPoint)) {
      return llvm::GlobalValue::ExternalLinkage;
    }
    return llvm::GlobalValue::InternalLinkage;
  }
  if (state.isElf() && isSharedLibrary(*state.elfBinary())) {
    return function.IsExternallyVisible ? llvm::GlobalValue::ExternalLinkage
                                        : llvm::GlobalValue::InternalLinkage;
  }
  if (function.Name == "main") {
    return llvm::GlobalValue::ExternalLinkage;
  }
  return llvm::GlobalValue::InternalLinkage;
}

void printUsage(const char *argv0) {
  std::cerr << "usage: " << argv0
            << " <elf-file|module.ll> [sla-file] "
               "(-a <address> -l <length> | -f <entry> | -n <name> | "
               "--all-confirmed) "
               "-o <output.ll> [--summary-json-out <path>] "
               "[--register-ssa-warning-out <path>] "
               "[--config <pipeline.json>] "
               "[--external-prototypes <prototypes.json>] "
               "[--semantic-hints <hints.json>] "
               "[--dump-stages <dir>] [--dump-stage-bitcode] [--start-stage <name>] "
               "[--manifest-out <path>] [--metrics-json <path>] "
               "[--register-ssa-summary] "
               "[--skip-runtime] "
               "[--native-decode-mode gtirb|internal] [--gtirb <path>] "
               "[--decode-seed-limit <count>] "
               "[--memory-model inttoptr|global-array] [-p root-sla-dir] "
               "[-s pspec-file]\n"
               "\n"
               "standalone modes:\n"
               "  --list-stages              print the stage registry as JSON\n"
               "  --register-read-audit      audit residual register reads in an IR input (read-only)\n"
               "  --interface-closure        print the use closure (kept params/returns, read-only)\n"
               "  --materialize-interfaces   run closure+materialization on an IR input (debug)\n"
               "  --register-read-trace FN:VAL  print one read's provenance chain\n"
               "  --print-config [<path>]    print the effective pipeline "
               "config as JSON\n";
}

bool parseUint64(const std::string &text, uint64_t &value) {
  try {
    size_t parsed = 0;
    value = std::stoull(text, &parsed, 0);
    return parsed == text.size();
  } catch (const std::exception &) {
    return false;
  }
}

bool parseMemoryModel(const std::string &text,
                      notdec::bin2llvm::PcodeMemoryModel &model) {
  if (text == "inttoptr") {
    model = notdec::bin2llvm::PcodeMemoryModel::IntToPtr;
    return true;
  }
  if (text == "global-array") {
    model = notdec::bin2llvm::PcodeMemoryModel::GlobalArray;
    return true;
  }
  return false;
}

bool hasExtension(const std::string &path, llvm::StringRef extension) {
  return llvm::StringRef(path).ends_with_insensitive(extension);
}

bool isIRInputPath(const std::string &path) {
  return hasExtension(path, ".ll") || hasExtension(path, ".bc");
}

enum class NativeBinaryInputFormat {
  Elf,
  Pe,
};

std::optional<NativeBinaryInputFormat>
detectNativeBinaryInputFormat(const std::string &path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return std::nullopt;
  }
  unsigned char magic[4] = {};
  input.read(reinterpret_cast<char *>(magic), sizeof(magic));
  const std::streamsize size = input.gcount();
  if (size >= 4 && magic[0] == 0x7f && magic[1] == 'E' &&
      magic[2] == 'L' && magic[3] == 'F') {
    return NativeBinaryInputFormat::Elf;
  }
  if (size >= 2 && magic[0] == 'M' && magic[1] == 'Z') {
    return NativeBinaryInputFormat::Pe;
  }
  return std::nullopt;
}

std::optional<CliOptions> parseArgs(int argc, char **argv) {
  if (argc < 2) {
    return std::nullopt;
  }

  CliOptions options;
  int argIndex = 1;
  if (std::string(argv[argIndex]).rfind("-", 0) != 0) {
    options.ElfPath = argv[argIndex++];
  }
  if (!options.ElfPath.empty() && argIndex < argc &&
      std::string(argv[argIndex]).rfind("-", 0) != 0) {
    options.SpecOptions.SlaFileName = argv[argIndex++];
  }

  bool hasAddress = false;
  bool hasLength = false;
  for (; argIndex < argc; ++argIndex) {
    std::string flag = argv[argIndex];
    if (flag == "--all-confirmed") {
      options.AllConfirmed = true;
      continue;
    }
    if (flag == "--register-ssa-summary") {
      options.PrintRegisterSSASummary = true;
      continue;
    }
    if (flag == "--skip-runtime") {
      options.SkipRuntimeFunctions = true;
      continue;
    }
    if (flag == "--dump-stage-bitcode") {
      options.DumpStageBitcode = true;
      continue;
    }
    if (flag == "--list-stages") {
      options.ListStages = true;
      continue;
    }
    if (flag == "--register-read-audit") {
      options.RegisterReadAudit = true;
      continue;
    }
    if (flag == "--interface-closure") {
      options.InterfaceClosure = true;
      continue;
    }
    if (flag == "--materialize-interfaces") {
      options.MaterializeInterfaces = true;
      continue;
    }
    if (flag == "--register-read-trace") {
      if (argIndex + 1 >= argc) {
        std::cerr << "flag has no value: " << flag << '\n';
        return std::nullopt;
      }
      options.RegisterReadTrace = argv[++argIndex];
      continue;
    }
    if (flag == "--print-config") {
      options.HasPrintConfig = true;
      if (argIndex + 1 < argc && argv[argIndex + 1][0] != '-') {
        options.PrintConfigPath = argv[++argIndex];
      }
      continue;
    }
    if (argIndex + 1 >= argc) {
      std::cerr << "flag has no value: " << flag << '\n';
      return std::nullopt;
    }

    std::string value = argv[++argIndex];
    if (flag == "-a") {
      if (!parseUint64(value, options.Address)) {
        std::cerr << "invalid address: " << value << '\n';
        return std::nullopt;
      }
      hasAddress = true;
    } else if (flag == "-f") {
      uint64_t entry = 0;
      if (!parseUint64(value, entry)) {
        std::cerr << "invalid function entry: " << value << '\n';
        return std::nullopt;
      }
      options.FunctionEntry = entry;
    } else if (flag == "-n") {
      options.FunctionName = std::move(value);
    } else if (flag == "-l") {
      if (!parseUint64(value, options.Length) || options.Length == 0) {
        std::cerr << "invalid length: " << value << '\n';
        return std::nullopt;
      }
      hasLength = true;
    } else if (flag == "-o") {
      options.OutputPath = std::move(value);
    } else if (flag == "--summary-json-out") {
      options.SummaryJsonPath = std::move(value);
    } else if (flag == "--register-ssa-warning-out") {
      options.RegisterSSAWarningPath = std::move(value);
    } else if (flag == "--config") {
      options.ConfigPath = std::move(value);
    } else if (flag == "--external-prototypes") {
      options.ExternalPrototypesPath = std::move(value);
    } else if (flag == "--semantic-hints") {
      options.SemanticHintsPath = std::move(value);
    } else if (flag == "--dump-stages") {
      options.DumpStagesDir = std::move(value);
    } else if (flag == "--start-stage") {
      options.StartStage = std::move(value);
    } else if (flag == "--manifest-out") {
      options.ManifestPath = std::move(value);
    } else if (flag == "--metrics-json") {
      options.MetricsJsonPath = std::move(value);
    } else if (flag == "--native-decode-mode") {
      if (value == "gtirb") {
        options.DecodeMode = notdec::bin2llvm::NativeDecodeMode::Gtirb;
      } else if (value == "internal") {
        options.DecodeMode = notdec::bin2llvm::NativeDecodeMode::Internal;
      } else {
        std::cerr << "invalid native decode mode: " << value << '\n';
        return std::nullopt;
      }
    } else if (flag == "--gtirb") {
      options.GtirbOptions.GtirbPath = std::move(value);
    } else if (flag == "--ddisasm") {
      options.GtirbOptions.DdisasmPath = std::move(value);
    } else if (flag == "--decode-seed-limit") {
      uint64_t limit = 0;
      if (!parseUint64(value, limit)) {
        std::cerr << "invalid decode seed limit: " << value << '\n';
        return std::nullopt;
      }
      options.DecodeOptions.MaxDecodedSeeds = limit;
    } else if (flag == "--memory-model") {
      if (!parseMemoryModel(value, options.MemoryModel)) {
        std::cerr << "invalid memory model: " << value << '\n';
        return std::nullopt;
      }
    } else if (flag == "-p") {
      options.SpecOptions.RootSlaDir = std::move(value);
    } else if (flag == "-s") {
      options.SpecOptions.PspecFileName = std::move(value);
    } else {
      std::cerr << "unknown flag: " << flag << '\n';
      return std::nullopt;
    }
  }

  if (options.ListStages || options.HasPrintConfig ||
      options.RegisterReadAudit || options.InterfaceClosure ||
      options.MaterializeInterfaces) {
    return options;
  }
  if (options.ElfPath.empty()) {
    std::cerr << "missing input file\n";
    return std::nullopt;
  }

  unsigned selectionCount = 0;
  if (options.FunctionEntry) {
    ++selectionCount;
  }
  if (!options.FunctionName.empty()) {
    ++selectionCount;
  }
  if (options.AllConfirmed) {
    ++selectionCount;
  }
  if (hasAddress || hasLength) {
    ++selectionCount;
  }
  if (selectionCount != 1) {
    if (!isIRInputPath(options.ElfPath) || selectionCount != 0) {
      std::cerr << "choose exactly one of -a/-l, -f, -n, or --all-confirmed\n";
      return std::nullopt;
    }
  }
  if ((hasAddress || hasLength) && !hasAddress) {
    std::cerr << "missing -a <address>\n";
    return std::nullopt;
  }
  if ((hasAddress || hasLength) && !hasLength) {
    std::cerr << "missing -l <length>\n";
    return std::nullopt;
  }
  if (options.OutputPath.empty()) {
    std::cerr << "missing -o <output.ll>\n";
    return std::nullopt;
  }
  return options;
}

std::filesystem::path
defaultSpecRoot(const notdec::bin2llvm::NativeElfArchitectureSpec &archSpec) {
  return std::filesystem::path(NOTDEC_BIN2LLVM_DEFAULT_GHIDRA_SOURCE_DIR) /
         "Ghidra/Processors" / archSpec.ProcessorDir / "data/languages";
}

std::filesystem::path resolveCspecPath(
    const notdec::bin2llvm::SleighSpecOptions &options,
    const notdec::bin2llvm::NativeElfArchitectureSpec &archSpec) {
  if (options.RootSlaDir) {
    return std::filesystem::path(*options.RootSlaDir) / archSpec.CspecFileName;
  }
  return defaultSpecRoot(archSpec) / archSpec.CspecFileName;
}

bool resolveSpecOptions(
    const notdec::bin2llvm::NativeElfArchitectureSpec &archSpec,
    notdec::bin2llvm::SleighSpecOptions &options) {
  std::filesystem::path specRoot = defaultSpecRoot(archSpec);
  std::filesystem::path pspecPath = specRoot / archSpec.PspecFileName;
  if (!options.SlaFileName.empty()) {
    if (!options.PspecFileName && std::filesystem::exists(pspecPath)) {
      options.PspecFileName = pspecPath.string();
    }
    return true;
  }

  std::filesystem::path slaPath = specRoot / archSpec.SlaFileName;
  if (!std::filesystem::exists(slaPath)) {
    std::cerr << "could not find auto-selected sla file: "
              << slaPath.string() << '\n';
    return false;
  }

  options.SlaFileName = slaPath.string();
  if (!options.PspecFileName && std::filesystem::exists(pspecPath)) {
    options.PspecFileName = pspecPath.string();
  }
  return true;
}

std::string entryFunctionName(uint64_t entry) {
  std::ostringstream stream;
  stream << "notdec_native_" << std::hex << entry;
  return stream.str();
}

std::string hexAddress(uint64_t address) {
  std::ostringstream stream;
  stream << std::hex << address;
  return stream.str();
}

std::string sanitizeLlvmFunctionName(const std::string &name) {
  std::string result;
  result.reserve(name.size());
  for (char ch : name) {
    bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '.';
    result.push_back(ok ? ch : '_');
  }
  if (result.empty()) {
    return "";
  }
  if (result.front() >= '0' && result.front() <= '9') {
    result.insert(result.begin(), '_');
  }
  return result;
}

std::string jsonEscape(const std::string &text) {
  std::string escaped;
  escaped.reserve(text.size());
  for (char ch : text) {
    switch (ch) {
    case '"':
      escaped += "\\\"";
      break;
    case '\\':
      escaped += "\\\\";
      break;
    case '\n':
    case '\r':
    case '\t':
      escaped += ' ';
      break;
    default:
      escaped += ch;
      break;
    }
  }
  return escaped;
}

template <typename BinaryT>
notdec::bin2llvm::NativeProgramState
runNativeDiscovery(const BinaryT &binary,
                   const CliOptions &options) {
  notdec::bin2llvm::NativeSleighDecodeOptions decodeOptions =
      options.DecodeOptions;
  notdec::bin2llvm::NativeGtirbDecodeOptions gtirbOptions =
      options.GtirbOptions;
  notdec::bin2llvm::NativeRuntimeFilterOptions runtimeFilter;
  runtimeFilter.SkipRuntimeFunctions = options.SkipRuntimeFunctions;
  decodeOptions.RuntimeFilter = runtimeFilter;
  gtirbOptions.RuntimeFilter = runtimeFilter;
  gtirbOptions.ElfPath = options.ElfPath;
  notdec::bin2llvm::NativeProgramState state(binary);
  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createElfLoadAnalyzer());
  manager.addAnalyzer(notdec::bin2llvm::createRelocationPltAnalyzer());
  manager.addAnalyzer(notdec::bin2llvm::createElfEntryAnalyzer(runtimeFilter));
  manager.addAnalyzer(notdec::bin2llvm::createElfSymbolAnalyzer(runtimeFilter));
  manager.addAnalyzer(notdec::bin2llvm::createEhFrameAnalyzer());
  if (options.DecodeMode == notdec::bin2llvm::NativeDecodeMode::Gtirb) {
    decodeOptions.DecodeExistingBlocksOnly = true;
    manager.addAnalyzer(
        notdec::bin2llvm::createGtirbFunctionFactsAnalyzer(gtirbOptions));
    manager.addAnalyzer(
        notdec::bin2llvm::createSleighSeedInstructionAnalyzer(decodeOptions));
  } else {
    state.addNote("native internal seed-linear CFG discovery is disabled; "
                  "use --native-decode-mode gtirb");
  }
  manager.addAnalyzer(notdec::bin2llvm::createX86PcThunkAnalyzer());
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);
  return state;
}

uint64_t countBasicBlocks(const notdec::bin2llvm::NativeProgramState &state) {
  uint64_t count = 0;
  for (const auto &[entry, function] : state.functions()) {
    (void)entry;
    count += function.Blocks.size();
  }
  return count;
}

bool writeSummaryJson(const notdec::bin2llvm::NativeProgramState &state,
                      const std::string &path) {
  using namespace notdec::bin2llvm;

  std::ofstream output(path);
  if (!output) {
    std::cerr << "failed to open summary json: " << path << '\n';
    return false;
  }

  std::map<NativeFunctionConfidence, uint64_t> confidenceCounts;
  for (const auto &[address, seed] : state.functionSeeds()) {
    (void)address;
    ++confidenceCounts[seed.Confidence];
  }

  std::map<NativeXrefKind, uint64_t> xrefKindCounts;
  for (const NativeXref &xref : state.xrefs()) {
    ++xrefKindCounts[xref.Kind];
  }

  std::map<NativeUnresolvedFlowKind, uint64_t> unresolvedFlowCounts;
  for (const NativeUnresolvedFlow &flow : state.unresolvedFlows()) {
    ++unresolvedFlowCounts[flow.Kind];
  }

  output << "{\n";
  output << "  \"function_seeds\": " << state.functionSeeds().size() << ",\n";
  output << "  \"function_worklist\": " << state.functionWorklist().size()
         << ",\n";
  output << "  \"confirmed_functions\": " << state.functions().size() << ",\n";
  output << "  \"basic_blocks\": " << countBasicBlocks(state) << ",\n";
  output << "  \"instructions\": " << state.instructions().size() << ",\n";
  output << "  \"sources\": {\n";
  bool firstSource = true;
  for (const auto &[source, count] : state.sourceCounts()) {
    output << (firstSource ? "" : ",\n");
    output << "    \"" << jsonEscape(source) << "\": " << count;
    firstSource = false;
  }
  output << "\n  },\n";
  output << "  \"confidence\": {\n";
  output << "    \"high\": "
         << confidenceCounts[NativeFunctionConfidence::High] << ",\n";
  output << "    \"medium\": "
         << confidenceCounts[NativeFunctionConfidence::Medium] << ",\n";
  output << "    \"low\": "
         << confidenceCounts[NativeFunctionConfidence::Low] << "\n";
  output << "  },\n";
  output << "  \"xrefs\": {\n";
  output << "    \"total\": " << state.xrefs().size() << ",\n";
  output << "    \"flow\": " << xrefKindCounts[NativeXrefKind::Flow]
         << ",\n";
  output << "    \"call\": " << xrefKindCounts[NativeXrefKind::Call]
         << ",\n";
  output << "    \"data\": " << xrefKindCounts[NativeXrefKind::Data]
         << ",\n";
  output << "    \"string\": " << xrefKindCounts[NativeXrefKind::String]
         << "\n";
  output << "  },\n";
  output << "  \"unresolved_indirect_flows\": {\n";
  output << "    \"total\": " << state.unresolvedFlows().size() << ",\n";
  output << "    \"indirect call\": "
         << unresolvedFlowCounts[NativeUnresolvedFlowKind::IndirectCall]
         << ",\n";
  output << "    \"indirect branch\": "
         << unresolvedFlowCounts[NativeUnresolvedFlowKind::IndirectBranch]
         << ",\n";
  output << "    \"indirect tail branch\": "
         << unresolvedFlowCounts[NativeUnresolvedFlowKind::IndirectTailBranch]
         << "\n";
  output << "  },\n";
  output << "  \"notes\": " << state.notes().size() << "\n";
  output << "}\n";
  return true;
}

std::string tsvEscape(const std::string &text) {
  std::string escaped;
  escaped.reserve(text.size());
  for (char ch : text) {
    if (ch == '\t' || ch == '\n' || ch == '\r') {
      escaped += ' ';
    } else {
      escaped += ch;
    }
  }
  return escaped;
}

bool writeRegisterSSAWarnings(
    const notdec::bin2llvm::NativeRegisterEliminationSummary &summary,
    const std::string &path) {
  std::ofstream output(path);
  if (!output) {
    std::cerr << "failed to open register SSA warning file: " << path << '\n';
    return false;
  }

  output << "function\tcallee\tregister\tkind\treason\tuses"
         << "\trange_offset\trange_width\n";
  for (const notdec::bin2llvm::NativeRegisterEliminationWarning &warning :
       summary.Warnings) {
    output << tsvEscape(warning.FunctionName) << '\t'
           << tsvEscape(warning.CalleeName) << '\t'
           << tsvEscape(warning.RegisterName) << '\t'
           << tsvEscape(warning.Kind) << '\t'
           << tsvEscape(warning.Reason) << '\t' << warning.Uses << '\t'
           << warning.RangeBitOffset << '\t' << warning.RangeBitWidth << '\n';
  }
  return true;
}

// 盘点最终 IR 里剩下的 notdec.unknown 占位：打印归因直方图，用来回答
// "剩下的 unknown 到底是什么"（调用边界丢的 / 入口闸门拒绝的 / 真有缺口）。
// 只在 --register-ssa-summary 下打印：默认路径的 stderr 必须保持干净
// （cli-signature-rewrite smoke 用 require_empty 检查）。
void reportRemainingUnknownValues(llvm::Module &module,
                                  bool abiForAllFunctions) {
  std::map<std::string, uint64_t> counts =
      notdec::bin2llvm::countRemainingUnknownValues(module);
  uint64_t total = 0;
  for (const auto &[key, count] : counts) {
    (void)key;
    total += count;
  }
  std::cerr << "notdec.unknown remaining: total=" << total;
  bool first = true;
  for (const auto &[key, count] : counts) {
    std::cerr << (first ? " [" : ", ") << key << "=" << count;
    first = false;
  }
  std::cerr << (first ? "" : "]") << '\n';
  // 产物审计：寄存器值的来源不变量（logs/20260927-02-native-register-value-source-plan.md）。
  // local_register_reads 是“接口可改的内部函数里还残留的寄存器 global 读”，不变量 I1
  // 要求它为 0；boundary_register_reads 是边界函数（外部可见/地址被取）里的读，允许
  // 但单独计数（I3）。unknowns 按 reason 分类，I2 要求其中不再有“建模缺口”类。
  notdec::bin2llvm::NativeRegisterValueSourceAudit audit =
      notdec::bin2llvm::auditNativeRegisterValueSources(
          module, abiForAllFunctions);
  uint64_t auditUnknowns = 0;
  for (const auto &[reason, count] : audit.UnknownValuesByReason) {
    (void)reason;
    auditUnknowns += count;
  }
  std::cerr << "Native register value sources: local_register_reads="
            << audit.LocalRegisterReads
            << " boundary_register_reads=" << audit.BoundaryRegisterReads
            << " partial_write_helpers=" << audit.PartialWriteHelpers
            << " clobber_placeholders=" << audit.ClobberPlaceholders
            << " abi_undefined_values=" << audit.AbiUndefinedValues
            << " unknowns=" << auditUnknowns;
  for (const auto &[reason, count] : audit.UnknownValuesByReason) {
    std::cerr << " " << reason << "=" << count;
  }
  std::cerr << '\n';
}

bool resolveFunctionRange(const notdec::bin2llvm::NativeProgramState &state,
                          CliOptions &options) {
  if (!options.FunctionEntry && options.FunctionName.empty()) {
    return true;
  }

  const notdec::bin2llvm::NativeFunction *function = nullptr;
  if (options.FunctionEntry) {
    function = state.functionAt(*options.FunctionEntry);
  } else {
    for (const auto &[entry, candidate] : state.functions()) {
      (void)entry;
      if (candidate.Name != options.FunctionName) {
        continue;
      }
      if (function != nullptr) {
        std::cerr << "native discovery found duplicate function name: "
                  << options.FunctionName << '\n';
        return false;
      }
      function = &candidate;
    }
  }
  if (function == nullptr) {
    if (options.FunctionEntry) {
      std::cerr << "native discovery did not confirm function at 0x" << std::hex
                << *options.FunctionEntry << std::dec << '\n';
    } else {
      std::cerr << "native discovery did not confirm function named "
                << options.FunctionName << '\n';
    }
    return false;
  }
  if (function->RangeEnd <= function->Entry) {
    std::cerr << "native function has empty range at 0x" << std::hex
              << function->Entry << std::dec << '\n';
    return false;
  }

  options.Address = function->Entry;
  options.Length = function->RangeEnd - function->Entry;
  options.FunctionBlockRanges.clear();
  options.FunctionBlockSuccessors.clear();
  for (const notdec::bin2llvm::NativeBasicBlock &block : function->Blocks) {
    options.FunctionBlockRanges.push_back({block.Start, block.End});
    options.FunctionBlockSuccessors.emplace(block.Start, block.Successors);
  }
  if (!options.FunctionEntry) {
    options.FunctionEntry = function->Entry;
  }
  return true;
}

std::vector<std::pair<uint64_t, uint64_t>> blockRanges(
    const notdec::bin2llvm::NativeFunction &function) {
  std::vector<std::pair<uint64_t, uint64_t>> ranges;
  ranges.reserve(function.Blocks.size());
  for (const notdec::bin2llvm::NativeBasicBlock &block : function.Blocks) {
    ranges.push_back({block.Start, block.End});
  }
  std::stable_sort(ranges.begin(), ranges.end(),
                   [&](const auto &lhs, const auto &rhs) {
                     if (lhs.first == function.Entry) {
                       return rhs.first != function.Entry;
                     }
                     if (rhs.first == function.Entry) {
                       return false;
                     }
                     return lhs.first < rhs.first;
                   });
  return ranges;
}

std::unordered_map<uint64_t, std::vector<uint64_t>> blockSuccessors(
    const notdec::bin2llvm::NativeFunction &function) {
  std::unordered_map<uint64_t, std::vector<uint64_t>> successors;
  for (const notdec::bin2llvm::NativeBasicBlock &block : function.Blocks) {
    successors.emplace(block.Start, block.Successors);
  }
  return successors;
}

std::unordered_map<uint64_t, uint64_t> blockRangesByStart(
    const std::vector<std::pair<uint64_t, uint64_t>> &ranges) {
  std::unordered_map<uint64_t, uint64_t> result;
  for (const auto &[start, end] : ranges) {
    result.emplace(start, end);
  }
  return result;
}

std::unordered_map<uint64_t, uint64_t> blockRangesByStart(
    const notdec::bin2llvm::NativeFunction &function) {
  std::unordered_map<uint64_t, uint64_t> ranges;
  for (const notdec::bin2llvm::NativeBasicBlock &block : function.Blocks) {
    ranges.emplace(block.Start, block.End);
  }
  return ranges;
}

bool shouldLowerNativeFunction(
    const notdec::bin2llvm::NativeProgramState &state,
    const notdec::bin2llvm::NativeFunction &function,
    bool skipRuntimeFunctions) {
  if (function.RangeEnd <= function.Entry) {
    return false;
  }
  return !skipRuntimeFunctions ||
         !notdec::bin2llvm::isNativeRuntimeFunction(state, function);
}

// PLT 桩是链接器生成的跳板（.plt/.plt.got/.plt.sec 里 16 字节一条），不是
// 用户代码。lifted IR 里真实调用点已经通过 ExternalCallTargets 解析成对导入
// 符号的调用，留下桩函数只会带出 "tail call void %ptr(); ret unknown" 这类
// 噪声（hexx64 里 1070 个桩、145 条 return_clobber unknown）。这些桩函数在
// 产物里也没有调用者，直接跳过；带 --skip-runtime 时它们本来就会被跳过。
bool isPltStubAddress(const notdec::bin2llvm::NativeProgramState &state,
                      uint64_t address) {
  const notdec::bin2llvm::NativeLinkedImage &image = state.linkedImage();
  if (image.pltEntryAtStub(address) != nullptr) {
    return true;
  }
  static constexpr const char *PltSections[] = {".plt", ".plt.got", ".plt.sec"};
  for (const notdec::bin2llvm::NativeLinkedSection &section :
       image.sections()) {
    bool isPltSection = false;
    for (const char *name : PltSections) {
      isPltSection |= section.Name == name;
    }
    if (isPltSection && address >= section.Address &&
        address < section.Address + section.Size) {
      return true;
    }
  }
  return false;
}

bool moduleVerifies(const llvm::Module &module, std::string &message) {
  std::string buffer;
  llvm::raw_string_ostream stream(buffer);
  bool failed = llvm::verifyModule(module, &stream);
  stream.flush();
  if (failed) {
    message = buffer;
  }
  return !failed;
}

void attachMemoryMapMetadata(
    llvm::Module &module, const notdec::bin2llvm::NativeProgramState &state) {
  llvm::LLVMContext &context = module.getContext();
  const notdec::bin2llvm::NativeLinkedImage &image = state.linkedImage();
  std::vector<llvm::Metadata *> entries;
  for (const notdec::bin2llvm::NativeLinkedMemoryRange &range :
       image.memoryRanges()) {
    std::vector<llvm::Metadata *> fields = {
        llvm::MDString::get(context, "start=0x" + hexAddress(range.Start)),
        llvm::MDString::get(context, "end=0x" + hexAddress(range.end())),
        llvm::MDString::get(context,
                            std::string("read=") +
                                (range.Readable ? "true" : "false")),
        llvm::MDString::get(context,
                            std::string("write=") +
                                (range.Writable ? "true" : "false")),
        llvm::MDString::get(context,
                            std::string("execute=") +
                                (range.Executable ? "true" : "false")),
        llvm::MDString::get(
            context, std::string("relro=") +
                         (image.isRelroAddress(range.Start) ? "true" : "false")),
    };
    entries.push_back(llvm::MDNode::get(context, fields));
  }
  module.getOrInsertNamedMetadata("notdec.memory_map")->addOperand(
      llvm::MDNode::get(context, entries));
  // Precise PT_GNU_RELRO ranges: a PT_LOAD range can be only partly
  // RELRO-frozen, so the per-range flag above is complemented by the
  // exact [start, end) intervals recorded here.
  std::vector<llvm::Metadata *> relroEntries;
  for (const notdec::bin2llvm::NativeAddressRange &range :
       image.relroRanges()) {
    std::vector<llvm::Metadata *> fields = {
        llvm::MDString::get(context, "start=0x" + hexAddress(range.Start)),
        llvm::MDString::get(context, "end=0x" + hexAddress(range.End)),
    };
    relroEntries.push_back(llvm::MDNode::get(context, fields));
  }
  module.getOrInsertNamedMetadata("notdec.relro")->addOperand(
      llvm::MDNode::get(context, relroEntries));
}

bool attachDefaultAbiMetadata(
    llvm::Module &module,
    const notdec::bin2llvm::SleighSpecOptions &specOptions,
    const notdec::bin2llvm::NativeElfArchitectureSpec &archSpec) {
  std::filesystem::path cspecPath = resolveCspecPath(specOptions, archSpec);
  std::string errorMessage;
  std::optional<notdec::bin2llvm::NativeAbiSpec> abi =
      notdec::bin2llvm::parseGhidraCspecDefaultAbi(cspecPath.string(),
                                                   errorMessage);
  if (!abi) {
    std::cerr << "failed to parse ABI cspec " << cspecPath.string() << ": "
              << errorMessage << '\n';
    return false;
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, *abi);
  return true;
}

bool ensureDefaultAbiMetadata(
    llvm::Module &module,
    const notdec::bin2llvm::SleighSpecOptions &specOptions) {
  if (notdec::bin2llvm::readNativeAbiMetadata(module)) {
    return true;
  }
  return attachDefaultAbiMetadata(
      module, specOptions,
      notdec::bin2llvm::NativeElfArchitectureSpec{"x86", "x86-64.sla",
                                                  "x86-64.pspec",
                                                  "x86-64-gcc.cspec"});
}

std::unique_ptr<llvm::Module> buildConfirmedModule(
    llvm::LLVMContext &context,
    const notdec::bin2llvm::NativeProgramState &state,
    notdec::bin2llvm::LiefElfLoadImage &loadImage,
    const notdec::bin2llvm::SleighSpecOptions &specOptions,
    notdec::bin2llvm::PcodeMemoryModel memoryModel,
    bool skipRuntimeFunctions,
    const notdec::bin2llvm::NativeAddressResolver &addressResolver,
    std::string &errorMessage) {
  auto module =
      std::make_unique<llvm::Module>("notdec.bin2llvm.native.confirmed", context);

  unsigned appended = 0;
  unsigned skippedRuntime = 0;
  unsigned skippedPltStubs = 0;
  // One parsed SLEIGH spec for every function.  Reparsing the .sla per
  // function used to dominate the confirmed-module build (about a third of a
  // wrk run); the discovery decoder already reuses one engine the same way.
  notdec::bin2llvm::SleighInstructionDecoder pcodeDecoder(loadImage, specOptions,
                                                          std::cerr);
  for (const auto &[entry, function] : state.functions()) {
    (void)entry;
    if (isPltStubAddress(state, function.Entry)) {
      ++skippedPltStubs;
      continue;
    }
    if (!shouldLowerNativeFunction(state, function, skipRuntimeFunctions)) {
      if (function.RangeEnd > function.Entry && skipRuntimeFunctions) {
        ++skippedRuntime;
      }
      continue;
    }
    if (function.IsPcThunk) {
      continue;
    }

    auto program = pcodeDecoder.collectPcode(
        blockRanges(function), /*preserveRangeOrder=*/true, std::cerr);
    if (program.Ops.empty() && function.Blocks.empty()) {
      std::cerr << "skip native function 0x" << std::hex << function.Entry
                << std::dec << ": empty p-code\n";
      continue;
    }

    notdec::bin2llvm::PcodeLoweringConfig config;
    config.ModuleName = "notdec.bin2llvm.native.confirmed.check";
    config.MemoryModel = memoryModel;
    config.EntryAddress = function.Entry;
    auto resolverIt = addressResolver.internalFunctions().find(function.Entry);
    if (resolverIt == addressResolver.internalFunctions().end()) {
      continue;
    }
    config.EntryFunctionName = resolverIt->second.Name;
    config.EntryFunctionLinkage = nativeFunctionLinkage(state, function);
    config.AddressResolverPtr = &addressResolver;
    config.BlockRanges = blockRangesByStart(function);
    config.BlockSuccessors = blockSuccessors(function);

    llvm::LLVMContext checkContext;
    std::string checkError;
    auto checkModule = notdec::bin2llvm::buildPcodeModule(
        checkContext, program, config, checkError);
    if (!checkModule) {
      std::cerr << "skip native function 0x" << std::hex << function.Entry
                << std::dec << ": " << checkError << '\n';
      continue;
    }
    std::string verifyMessage;
    if (!moduleVerifies(*checkModule, verifyMessage)) {
      std::cerr << "skip native function 0x" << std::hex << function.Entry
                << std::dec << ": " << verifyMessage;
      continue;
    }

    if (!notdec::bin2llvm::appendPcodeFunction(context, *module, program,
                                               config, errorMessage)) {
      return nullptr;
    }
    ++appended;
  }

  if (skippedRuntime != 0) {
    std::cerr << "skipped runtime native functions: " << skippedRuntime
              << '\n';
  }
  if (skippedPltStubs != 0) {
    std::cerr << "skipped PLT stub native functions: " << skippedPltStubs
              << '\n';
  }

  if (appended == 0) {
    errorMessage = "no confirmed native functions lowered successfully";
    return nullptr;
  }
  return module;
}

// --- 指标输出 --------------------------------------------------------------
//
// 把"这一轮到底还剩多少洞"变成机器可读的一段数据：按 reason/function/callee
// 的 unknown 计数、ABI 未定义位（!notdec.abi_undefined，不算建模缺口）、裸
// 寄存器读、poison、模块规模和 verify 结果。配合 scripts/native-metrics-run.sh
// 做配置矩阵对比，避免每轮实验都用临时 grep 统计（口径会漂，主次会看错）。
std::optional<std::string> metadataField(const llvm::MDNode *node,
                                         llvm::StringRef key) {
  if (node == nullptr) {
    return std::nullopt;
  }
  std::string prefix = (key + "=").str();
  for (const llvm::MDOperand &operand : node->operands()) {
    auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
    if (text == nullptr) {
      continue;
    }
    llvm::StringRef value = text->getString();
    if (value.starts_with(prefix)) {
      return value.drop_front(prefix.size()).str();
    }
  }
  return std::nullopt;
}

void writeJsonCountMap(std::ostream &output,
                       const std::map<std::string, uint64_t> &counts,
                       const std::string &indent) {
  if (counts.empty()) {
    output << "{}";
    return;
  }
  output << "{\n";
  bool first = true;
  for (const auto &[key, count] : counts) {
    output << (first ? "" : ",\n");
    output << indent << "  \"" << jsonEscape(key) << "\": " << count;
    first = false;
  }
  output << "\n" << indent << "}";
}

struct MetricsJsonCounts {
  uint64_t UnknownCalls = 0;
  uint64_t AbiUndefinedCalls = 0;
  uint64_t RegisterVarargUnknownCalls = 0;
  uint64_t PoisonOperandInstructions = 0;
  std::set<const llvm::MDNode *> UnknownSources;
  // 同一个 !notdec.unknown.source 节点常被多个 unknown 调用引用，所以按
  // reason 统计时同时给 calls 和 sources 两个口径（交接文档里的表用的是 sources）。
  std::map<const llvm::MDNode *, std::string> SourceReason;
  std::map<std::string, uint64_t> UnknownByReason;
  std::map<std::string, uint64_t> UnknownByFunction;
  std::map<std::string, uint64_t> UnknownByCallee;
  std::map<std::string, uint64_t> AbiUndefinedByCallee;
};

MetricsJsonCounts collectMetricsJsonCounts(llvm::Module &module) {
  MetricsJsonCounts counts;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        for (const llvm::Use &operand : instruction.operands()) {
          if (llvm::isa<llvm::PoisonValue>(operand.get())) {
            ++counts.PoisonOperandInstructions;
            break;
          }
        }
        auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          continue;
        }
        llvm::StringRef name = callee->getName();
        if (name.starts_with("notdec.register.vararg_unknown.")) {
          ++counts.RegisterVarargUnknownCalls;
          continue;
        }
        if (!name.starts_with("notdec.unknown.")) {
          continue;
        }
        const llvm::MDNode *source = call->getMetadata("notdec.unknown.source");
        if (call->getMetadata("notdec.abi_undefined") != nullptr) {
          ++counts.AbiUndefinedCalls;
          ++counts.AbiUndefinedByCallee[metadataField(source, "callee")
                                           .value_or("")];
          continue;
        }
        std::string reason =
            metadataField(source, "reason").value_or("no_reason");
        if (source != nullptr) {
          counts.UnknownSources.insert(source);
          counts.SourceReason.emplace(source, reason);
        }
        ++counts.UnknownCalls;
        ++counts.UnknownByReason[reason];
        ++counts.UnknownByFunction[function.getName().str()];
        ++counts.UnknownByCallee[metadataField(source, "callee").value_or("")];
      }
    }
  }
  return counts;
}

bool writeMetricsJson(llvm::Module &module, const std::string &path,
                      const std::string &inputPath,
                      const notdec::bin2llvm::NativeConfig &config,
                      bool abiForAllFunctions) {
  std::ofstream output(path);
  if (!output) {
    std::cerr << "failed to open metrics json: " << path << '\n';
    return false;
  }

  MetricsJsonCounts counts = collectMetricsJsonCounts(module);
  notdec::bin2llvm::NativeRegisterValueSourceAudit audit =
      notdec::bin2llvm::auditNativeRegisterValueSources(module,
                                                        abiForAllFunctions);
  notdec::bin2llvm::RegisterReadProvenanceAnalysis provenance(module);

  uint64_t definitions = 0;
  uint64_t declarations = 0;
  uint64_t blocks = 0;
  uint64_t instructions = 0;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      ++declarations;
      continue;
    }
    ++definitions;
    blocks += function.size();
    instructions += function.getInstructionCount();
  }

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verified = !llvm::verifyModule(module, &verifyStream);

  output << "{\n";
  output << "  \"schema_version\": 1,\n";
  output << "  \"input\": \"" << jsonEscape(inputPath) << "\",\n";
  output << "  \"config\": \"" << jsonEscape(config.SourcePath) << "\",\n";
  output << "  \"abi_for_all_functions\": "
         << (abiForAllFunctions ? "true" : "false") << ",\n";
  output << "  \"stages\": [";
  bool firstStage = true;
  for (const notdec::bin2llvm::NativeStageConfig &stage : config.Pipeline) {
    output << (firstStage ? "" : ", ") << "\"" << jsonEscape(stage.Name)
           << "\"";
    firstStage = false;
  }
  output << "],\n";
  output << "  \"module\": {\n";
  output << "    \"definitions\": " << definitions << ",\n";
  output << "    \"declarations\": " << declarations << ",\n";
  output << "    \"globals\": " << module.global_size() << ",\n";
  output << "    \"blocks\": " << blocks << ",\n";
  output << "    \"instructions\": " << instructions << "\n";
  output << "  },\n";
  std::map<std::string, uint64_t> sourcesByReason;
  for (const auto &[node, reason] : counts.SourceReason) {
    (void)node;
    ++sourcesByReason[reason];
  }

  output << "  \"unknown\": {\n";
  output << "    \"calls\": " << counts.UnknownCalls << ",\n";
  output << "    \"sources\": " << counts.UnknownSources.size() << ",\n";
  output << "    \"register_vararg_calls\": "
         << counts.RegisterVarargUnknownCalls << ",\n";
  output << "    \"by_reason\": ";
  writeJsonCountMap(output, counts.UnknownByReason, "    ");
  output << ",\n    \"sources_by_reason\": ";
  writeJsonCountMap(output, sourcesByReason, "    ");
  output << ",\n    \"by_function\": ";
  writeJsonCountMap(output, counts.UnknownByFunction, "    ");
  output << ",\n    \"by_callee\": ";
  writeJsonCountMap(output, counts.UnknownByCallee, "    ");
  output << "\n  },\n";
  output << "  \"abi_undefined\": {\n";
  output << "    \"calls\": " << counts.AbiUndefinedCalls << ",\n";
  output << "    \"by_callee\": ";
  writeJsonCountMap(output, counts.AbiUndefinedByCallee, "    ");
  output << "\n  },\n";
  output << "  \"poison_operand_instructions\": "
         << counts.PoisonOperandInstructions << ",\n";
  uint64_t latentClobberReads = 0;
  for (const notdec::bin2llvm::RegisterReadProvenance &read :
       provenance.reads()) {
    if (read.Kind == notdec::bin2llvm::RegisterReadKind::Placeholder &&
        !read.Unobserved) {
      ++latentClobberReads;
    }
  }
  std::map<std::string, uint64_t> varargByStatus;
  for (const auto &[function, info] :
       provenance.summary().VarArgConsumption) {
    const auto sitesIt =
        provenance.summary().VarArgCallSites.find(function);
    if (sitesIt != provenance.summary().VarArgCallSites.end()) {
      varargByStatus[notdec::bin2llvm::varArgConsumptionKindName(info.Kind)] +=
          sitesIt->second;
    }
  }
  output << "  \"register_reads\": {\n";
  output << "    \"local\": " << audit.LocalRegisterReads << ",\n";
  output << "    \"boundary\": " << audit.BoundaryRegisterReads << ",\n";
  output << "    \"partial_write_helpers\": " << audit.PartialWriteHelpers
         << ",\n";
  output << "    \"clobber_placeholders\": " << audit.ClobberPlaceholders
         << ",\n";
  output << "    \"latent_clobber_reads\": " << latentClobberReads << ",\n";
  output << "    \"unobserved\": " << provenance.summary().Unobserved
         << ",\n";
  output << "    \"by_sink\": ";
  writeJsonCountMap(output, provenance.summary().Sinks, "    ");
  output << ",\n    \"vararg_by_status\": ";
  writeJsonCountMap(output, varargByStatus, "    ");
  output << "\n  },\n";
  output << "  \"verify\": {\"ok\": " << (verified ? "true" : "false")
         << ", \"error\": \"" << jsonEscape(verifyMessage) << "\"}\n";
  output << "}\n";
  return true;
}

int writeModule(const llvm::Module &module, const std::string &outputPath) {  std::error_code errorCode;
  llvm::raw_fd_ostream output(outputPath, errorCode);
  if (errorCode) {
    std::cerr << "failed to open output file: " << outputPath << ": "
              << errorCode.message() << '\n';
    return 1;
  }

  module.print(output, nullptr);
  return 0;
}

std::unique_ptr<llvm::Module> readIRModule(const std::string &inputPath,
                                           llvm::LLVMContext &context,
                                           std::string &errorMessage) {
  llvm::SMDiagnostic diagnostic;
  std::unique_ptr<llvm::Module> module =
      llvm::parseIRFile(inputPath, diagnostic, context);
  if (module) {
    return module;
  }

  std::string message;
  llvm::raw_string_ostream stream(message);
  diagnostic.print("notdec-native-llvm", stream);
  stream.flush();
  errorMessage = message;
  return nullptr;
}


void printStageRegistry(llvm::raw_ostream &OS) {
  using namespace notdec::bin2llvm;
  llvm::json::OStream J(OS, /*IndentSize=*/2);
  J.array([&] {
    for (const NativeStageDescriptor &Descriptor : nativeStageDescriptors()) {
      NativeStageConfig Stage;
      Stage.Kind = Descriptor.Kind;
      Stage.Name = Descriptor.Name.str();
      J.object([&] {
        J.attribute("stage", Descriptor.Name);
        J.attribute("repeatable", Descriptor.Repeatable);
        J.attribute("filterable", Descriptor.Filterable);
        llvm::json::Object Options = nativeStageOptionsToJson(Stage);
        J.attribute("default_options",
                    llvm::json::Value(std::move(Options)));
      });
    }
  });
  OS << "\n";
}

bool writeTextFile(const std::string &Path, llvm::StringRef Text);

bool writeManifestIfRequested(
    const CliOptions &Options,
    const notdec::bin2llvm::NativeConfig &Config) {
  if (Options.ManifestPath.empty()) {
    return true;
  }
  std::string Text;
  llvm::raw_string_ostream Stream(Text);
  llvm::json::OStream Json(Stream, /*IndentSize=*/2);
  Json.value(
      llvm::json::Value(notdec::bin2llvm::nativeConfigManifest(Config)));
  Stream.flush();
  Text += "\n";
  return writeTextFile(Options.ManifestPath, Text);
}

bool writeTextFile(const std::string &Path, llvm::StringRef Text) {
  std::error_code EC;
  llvm::raw_fd_ostream Output(Path, EC);
  if (EC) {
    std::cerr << "failed to write " << Path << ": " << EC.message() << '\n';
    return false;
  }
  Output << Text;
  return true;
}

} // namespace


// 快照（--dump-stage-bitcode）里要带上"地址被取/被 pin 的函数集合"：
// final-cleanup 的 preserveAddressTakenFunctions 用它生成 @llvm.used。
// 走 IR 输入重跑时没有 lift 现场，靠这份 named metadata 还原，保证快照重跑
// 与全量跑出同样的 IR。
void attachPreservedFunctionsMetadata(llvm::Module &module,
                                      const std::set<std::string> &names) {
  llvm::NamedMDNode *named =
      module.getOrInsertNamedMetadata("notdec.preserved.functions");
  if (named->getNumOperands() != 0 || names.empty()) {
    return;
  }
  llvm::LLVMContext &context = module.getContext();
  for (const std::string &name : names) {
    named->addOperand(llvm::MDNode::get(
        context, llvm::MDString::get(context, name)));
  }
}

std::set<std::string> readPreservedFunctionsMetadata(llvm::Module &module) {
  std::set<std::string> names;
  llvm::NamedMDNode *named =
      module.getNamedMetadata("notdec.preserved.functions");
  if (named == nullptr) {
    return names;
  }
  for (llvm::MDNode *node : named->operands()) {
    if (node->getNumOperands() == 1) {
      if (auto *text =
              llvm::dyn_cast<llvm::MDString>(node->getOperand(0).get())) {
        names.insert(text->getString().str());
      }
    }
  }
  return names;
}

// --start-stage：从配置 pipeline 的某个 stage 开始跑（截断它之前的 stage）。
// 配合 --dump-stages 的 stage 快照：lift 一次，之后只重跑 RE 及下游。
void applyStartStage(notdec::bin2llvm::NativeConfig &config,
                     const std::string &startStage) {
  if (startStage.empty()) {
    return;
  }
  size_t index = config.Pipeline.size();
  for (size_t i = 0; i < config.Pipeline.size(); ++i) {
    if (config.Pipeline[i].Name == startStage) {
      index = i;
      break;
    }
  }
  if (index == config.Pipeline.size()) {
    std::cerr << "warning: --start-stage '" << startStage
              << "' not found in pipeline\n";
    return;
  }
  config.Pipeline.erase(config.Pipeline.begin(), config.Pipeline.begin() + index);
}

// 命令行 --external-prototypes：覆盖配置里所有寄存器 stage 的
// external_prototypes。交互式迭代只需要改这份原型 JSON 重跑，不必再复制/
// 编辑一份 pipeline 配置。
void applyExternalPrototypesPath(notdec::bin2llvm::NativeConfig &config,
                                 const std::string &prototypesPath) {
  if (prototypesPath.empty()) {
    return;
  }
  std::string path = prototypesPath;
  llvm::SmallString<256> absolutePath;
  if (!llvm::sys::fs::real_path(prototypesPath, absolutePath)) {
    path = absolutePath.str().str();
  }
  std::string sha256;
  if (llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> buffer =
          llvm::MemoryBuffer::getFile(path)) {
    llvm::SHA256 hash;
    hash.update((*buffer)->getBuffer());
    sha256 = llvm::toHex(hash.final(), /*LowerCase=*/true);
  }
  bool applied = false;
  for (notdec::bin2llvm::NativeStageConfig &stage : config.Pipeline) {
    switch (stage.Kind) {
    case notdec::bin2llvm::NativeStageKind::LocalRegisterSSA:
      stage.LocalRegisterSSA.ExternalPrototypes = path;
      stage.LocalRegisterSSA.ResolvedExternalPrototypes = path;
      stage.LocalRegisterSSA.ExternalPrototypesSha256 = sha256;
      applied = true;
      break;
    case notdec::bin2llvm::NativeStageKind::RegisterDemandAnalysis:
      stage.RegisterDemand.ExternalPrototypes = path;
      stage.RegisterDemand.ResolvedExternalPrototypes = path;
      stage.RegisterDemand.ExternalPrototypesSha256 = sha256;
      applied = true;
      break;
    case notdec::bin2llvm::NativeStageKind::RegisterInterfaceRewrite:
      stage.RegisterInterfaceRewrite.ExternalPrototypesJsonPath = path;
      stage.RegisterInterfaceRewrite.ResolvedExternalPrototypes = path;
      stage.RegisterInterfaceRewrite.ExternalPrototypesSha256 = sha256;
      applied = true;
      break;
    case notdec::bin2llvm::NativeStageKind::RegisterElimination:
      stage.RegisterElimination.ExternalPrototypes = path;
      stage.RegisterElimination.ResolvedExternalPrototypes = path;
      stage.RegisterElimination.ExternalPrototypesSha256 = sha256;
      applied = true;
      break;
    default:
      break;
    }
  }
  if (!applied) {
    std::cerr << "warning: --external-prototypes had no register stage\n";
  }
}

int main(int argc, char **argv) {
  try {
    auto options = parseArgs(argc, argv);
    if (!options) {
      printUsage(argv[0]);
      return 1;
    }

    if (options->ListStages) {
      printStageRegistry(llvm::outs());
      return 0;
    }

    if (options->RegisterReadAudit) {
      if (options->ElfPath.empty()) {
        std::cerr << "--register-read-audit requires a module input\n";
        return 1;
      }
      llvm::LLVMContext context;
      std::string errorMessage;
      std::unique_ptr<llvm::Module> module =
          readIRModule(options->ElfPath, context, errorMessage);
      if (!module) {
        std::cerr << "failed to parse IR input: " << errorMessage << '\n';
        return 1;
      }
      notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(*module);
      analysis.print(llvm::outs());
      if (!options->RegisterReadTrace.empty()) {
        analysis.printTrace(options->RegisterReadTrace, llvm::outs());
      }
      return 0;
    }

    if (options->InterfaceClosure) {
      if (options->ElfPath.empty()) {
        std::cerr << "--interface-closure requires a module input\n";
        return 1;
      }
      llvm::LLVMContext context;
      std::string errorMessage;
      std::unique_ptr<llvm::Module> module =
          readIRModule(options->ElfPath, context, errorMessage);
      if (!module) {
        std::cerr << "failed to parse IR input: " << errorMessage << '\n';
        return 1;
      }
      notdec::bin2llvm::NativeInterfacePruningOptions closureOptions;
      notdec::bin2llvm::NativeInterfacePruningResult result =
          notdec::bin2llvm::analyzeNativeInterface(*module, closureOptions);
      notdec::bin2llvm::printNativeInterfacePruning(result, llvm::outs());
      return 0;
    }

    if (options->MaterializeInterfaces) {
      if (options->ElfPath.empty() || options->OutputPath.empty()) {
        std::cerr << "--materialize-interfaces requires input and -o\n";
        return 1;
      }
      llvm::LLVMContext context;
      std::string errorMessage;
      std::unique_ptr<llvm::Module> module =
          readIRModule(options->ElfPath, context, errorMessage);
      if (!module) {
        std::cerr << "failed to parse IR input: " << errorMessage << '\n';
        return 1;
      }
      notdec::bin2llvm::NativeInterfacePruningOptions closureOptions;
      notdec::bin2llvm::NativeInterfacePruningResult result =
          notdec::bin2llvm::analyzeNativeInterface(*module, closureOptions);
      notdec::bin2llvm::NativeInterfaceMaterializeSummary summary =
          notdec::bin2llvm::materializeNativeInterfaces(*module, result);
      llvm::errs() << "Native interface materialization: functions="
                   << summary.Functions
                   << " params_removed=" << summary.ParamsRemoved
                   << " return_fields_removed="
                   << summary.ReturnFieldsRemoved << "\n";
      auto writeStart = std::chrono::steady_clock::now();
      bool wrote = writeModule(*module, options->OutputPath);
      if (std::getenv("NOTDEC_TIMING") != nullptr) {
        double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                          writeStart)
                .count();
        std::cerr << "[timing] write-module: " << std::fixed
                  << std::setprecision(2) << seconds << " s\n";
      }
      return wrote;
    }

    notdec::bin2llvm::NativePipelineInput inputKind =
        isIRInputPath(options->ElfPath)
            ? notdec::bin2llvm::NativePipelineInput::IR
            : notdec::bin2llvm::NativePipelineInput::Binary;
    if (options->HasPrintConfig) {
      notdec::bin2llvm::NativeConfig config =
          notdec::bin2llvm::defaultNativeConfig(inputKind);
      if (!options->ConfigPath.empty()) {
        std::string error;
        auto loaded = notdec::bin2llvm::loadNativeConfig(
            options->ConfigPath, inputKind, error);
        if (!loaded) {
          std::cerr << "failed to load config: " << error << '\n';
          return 1;
        }
        config = std::move(*loaded);
      }
      if (!options->SemanticHintsPath.empty()) {
        std::string error;
        if (!notdec::bin2llvm::loadNativeSemanticHintsIntoConfig(
                options->SemanticHintsPath, config, error)) {
          std::cerr << "failed to load semantic hints: " << error << '\n';
          return 1;
        }
      }
      applyStartStage(config, options->StartStage);
      applyExternalPrototypesPath(config, options->ExternalPrototypesPath);
      std::string text;
      llvm::raw_string_ostream stream(text);
      notdec::bin2llvm::printNativeConfig(config, stream);
      stream.flush();
      if (options->PrintConfigPath.empty()) {
        llvm::outs() << text;
      } else if (!writeTextFile(options->PrintConfigPath, text)) {
        return 1;
      }
      return 0;
    }

    notdec::bin2llvm::NativeConfig config =
        notdec::bin2llvm::defaultNativeConfig(inputKind);
    if (!options->ConfigPath.empty()) {
      std::string error;
      auto loaded = notdec::bin2llvm::loadNativeConfig(
          options->ConfigPath, inputKind, error);
      if (!loaded) {
        std::cerr << "failed to load config: " << error << '\n';
        return 1;
      }
      config = std::move(*loaded);
    }
    if (!options->SemanticHintsPath.empty()) {
      std::string error;
      if (!notdec::bin2llvm::loadNativeSemanticHintsIntoConfig(
              options->SemanticHintsPath, config, error)) {
        std::cerr << "failed to load semantic hints: " << error << '\n';
        return 1;
      }
    }
    applyStartStage(config, options->StartStage);
    applyExternalPrototypesPath(config, options->ExternalPrototypesPath);

    if (isIRInputPath(options->ElfPath)) {
      llvm::LLVMContext context;
      std::string errorMessage;
      std::unique_ptr<llvm::Module> module =
          readIRModule(options->ElfPath, context, errorMessage);
      if (!module) {
        std::cerr << "failed to parse IR input: " << errorMessage << '\n';
        return 1;
      }
      if (!ensureDefaultAbiMetadata(*module, options->SpecOptions)) {
        return 1;
      }
      notdec::bin2llvm::NativePipelineContext pipeline{*module, config};
      // 快照重跑：还原"地址被取/pin 的函数"，final-cleanup 的 @llvm.used 才一致。
      pipeline.PreservedFunctions = readPreservedFunctionsMetadata(*module);
      pipeline.OutputPath = options->OutputPath;
      pipeline.DumpStagesDir = options->DumpStagesDir;
      pipeline.DumpStagesBitcode = options->DumpStageBitcode;
      pipeline.PrintSummary = options->PrintRegisterSSASummary;
      std::string pipelineError;
      auto pipelineStart = std::chrono::steady_clock::now();
      if (!notdec::bin2llvm::runNativePipeline(pipeline, pipelineError)) {
        std::cerr << "pipeline failed: " << pipelineError << '\n';
        return 1;
      }
      if (std::getenv("NOTDEC_TIMING") != nullptr) {
        double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                          pipelineStart)
                .count();
        std::cerr << "[timing] pipeline total: " << std::fixed
                  << std::setprecision(2) << seconds << " s\n";
      }
      if (!writeManifestIfRequested(*options, config)) {
        return 1;
      }
      if (!options->RegisterSSAWarningPath.empty() &&
          !writeRegisterSSAWarnings(pipeline.EliminationSummary,
                                    options->RegisterSSAWarningPath)) {
        return 1;
      }
      if (options->PrintRegisterSSASummary) {
        reportRemainingUnknownValues(*module, pipeline.AbiForAllFunctions);
      }
      if (!options->MetricsJsonPath.empty() &&
          !writeMetricsJson(*module, options->MetricsJsonPath,
                            options->ElfPath, config,
                            pipeline.AbiForAllFunctions)) {
        return 1;
      }
      auto writeStart = std::chrono::steady_clock::now();
      bool wrote = writeModule(*module, options->OutputPath);
      if (std::getenv("NOTDEC_TIMING") != nullptr) {
        double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                          writeStart)
                .count();
        std::cerr << "[timing] write-module: " << std::fixed
                  << std::setprecision(2) << seconds << " s\n";
      }
      return wrote;
    }

    std::optional<NativeBinaryInputFormat> inputFormat =
        detectNativeBinaryInputFormat(options->ElfPath);
    if (!inputFormat) {
      std::cerr << "failed to detect binary format: " << options->ElfPath
                << '\n';
      return 1;
    }
    std::unique_ptr<LIEF::ELF::Binary> binary;
    std::unique_ptr<LIEF::PE::Binary> peBinary;
    std::optional<notdec::bin2llvm::NativeElfArchitectureSpec> archSpec;
    if (*inputFormat == NativeBinaryInputFormat::Pe) {
      peBinary = LIEF::PE::Parser::parse(options->ElfPath);
      if (!peBinary) {
        std::cerr << "failed to parse PE: " << options->ElfPath << '\n';
        return 1;
      }
      archSpec = notdec::bin2llvm::nativePeArchitectureSpec(*peBinary);
      if (!archSpec) {
        std::cerr << notdec::bin2llvm::unsupportedNativePeArchitectureMessage(
                         *peBinary, "native LLVM lowering")
                  << '\n';
        return 1;
      }
    } else {
      binary = LIEF::ELF::Parser::parse(options->ElfPath);
      if (!binary) {
        std::cerr << "failed to parse ELF: " << options->ElfPath << '\n';
        return 1;
      }
      archSpec = notdec::bin2llvm::nativeElfArchitectureSpec(*binary);
      if (!archSpec) {
        std::cerr << notdec::bin2llvm::unsupportedNativeElfArchitectureMessage(
                         *binary, "native LLVM lowering")
                  << '\n';
        return 1;
      }
    }
    if (!resolveSpecOptions(*archSpec, options->SpecOptions)) {
      return 1;
    }
    std::unique_ptr<notdec::bin2llvm::NativeProgramState> selectedState;
    if (options->AllConfirmed || options->FunctionEntry ||
        !options->FunctionName.empty()) {
      if (options->FunctionEntry && !options->AllConfirmed) {
        options->DecodeOptions.InitialFunctionEntries.push_back(
            *options->FunctionEntry);
      }
      if (*inputFormat == NativeBinaryInputFormat::Pe) {
        selectedState =
            std::make_unique<notdec::bin2llvm::NativeProgramState>(
                runNativeDiscovery(*peBinary, *options));
      } else {
        selectedState =
            std::make_unique<notdec::bin2llvm::NativeProgramState>(
                runNativeDiscovery(*binary, *options));
      }
    }
    if (selectedState && !options->SummaryJsonPath.empty() &&
        !writeSummaryJson(*selectedState, options->SummaryJsonPath)) {
      return 1;
    }
    if (!selectedState && !options->SummaryJsonPath.empty()) {
      std::cerr << "--summary-json-out requires -f, -n, or --all-confirmed\n";
      return 1;
    }
    if (options->FunctionEntry || !options->FunctionName.empty()) {
      if (!resolveFunctionRange(*selectedState, *options)) {
        return 1;
      }
    }

    // One address resolver for the whole run (--all-confirmed included):
    // confirmed lowering, function-pointer slot metadata, preserved
    // functions and function identities all consume this same table
    // instead of rebuilding per-target plans.
    std::optional<notdec::bin2llvm::NativeAddressResolver> addressResolver;
    if (selectedState) {
      addressResolver.emplace(notdec::bin2llvm::buildNativeAddressResolver(
          *selectedState, options->SkipRuntimeFunctions));
    }
    // Single-function mode renames the entry function in the resolver
    // below; relocated-slot entries snapshot the resolver name at build
    // time, so remember the original name to translate slot metadata.
    std::string renamedEntryResolverName;
    std::string renamedEntryName;

    std::optional<notdec::bin2llvm::LiefElfLoadImage> loadImage;
    if (selectedState) {
      loadImage.emplace(selectedState->linkedImage(), std::cerr);
    } else if (*inputFormat == NativeBinaryInputFormat::Pe) {
      notdec::bin2llvm::NativeLinkedImage linkedImage =
          notdec::bin2llvm::NativeLinkedImage::build(*peBinary);
      loadImage.emplace(linkedImage, std::cerr);
    } else {
      loadImage.emplace(*binary, std::cerr);
    }
    if (!loadImage->hasExecutableBytes()) {
      return 1;
    }

    llvm::LLVMContext context;
    std::string errorMessage;
    std::unique_ptr<llvm::Module> module;
    if (options->AllConfirmed) {
      module = buildConfirmedModule(context, *selectedState, *loadImage,
                                    options->SpecOptions, options->MemoryModel,
                                    options->SkipRuntimeFunctions,
                                    *addressResolver, errorMessage);
    } else {
      notdec::bin2llvm::PcodeProgram program;
      if (!options->FunctionBlockRanges.empty()) {
        program = notdec::bin2llvm::collectSleighPcodeRanges(
            *loadImage, options->SpecOptions, options->FunctionBlockRanges,
            std::cerr, /*preserveRangeOrder=*/true);
      } else {
        program = notdec::bin2llvm::collectSleighPcode(
            *loadImage, options->SpecOptions, options->Address, options->Length,
            std::cerr);
      }
      if (program.Ops.empty() && options->FunctionBlockRanges.empty()) {
        return 1;
      }

      notdec::bin2llvm::PcodeLoweringConfig config;
      config.MemoryModel = options->MemoryModel;
      if (!options->FunctionName.empty()) {
        config.EntryFunctionName =
            sanitizeLlvmFunctionName(options->FunctionName);
      } else if (options->FunctionEntry) {
        config.EntryFunctionName = entryFunctionName(*options->FunctionEntry);
      }
      if (options->FunctionEntry) {
        config.EntryAddress = *options->FunctionEntry;
        if (selectedState) {
          if (const notdec::bin2llvm::NativeFunction *function =
                  selectedState->functionAt(*options->FunctionEntry)) {
            config.EntryFunctionLinkage =
                nativeFunctionLinkage(*selectedState, *function);
          }
        }
        if (addressResolver) {
          auto existing = addressResolver->internalFunctions().find(
              *options->FunctionEntry);
          bool glue = existing !=
                          addressResolver->internalFunctions().end() &&
                      existing->second.IsRuntimeGlue;
          if (existing != addressResolver->internalFunctions().end() &&
              existing->second.Name != config.EntryFunctionName) {
            renamedEntryResolverName = existing->second.Name;
            renamedEntryName = config.EntryFunctionName;
          }
          addressResolver->addInternalFunction(
              *options->FunctionEntry, config.EntryFunctionName, glue);
          config.AddressResolverPtr = &*addressResolver;
        }
        config.BlockRanges = blockRangesByStart(options->FunctionBlockRanges);
        config.BlockSuccessors = options->FunctionBlockSuccessors;
      }
      module = notdec::bin2llvm::buildPcodeModule(context, program, config,
                                                  errorMessage);
    }
    if (!module) {
      std::cerr << "failed to lower p-code: " << errorMessage << '\n';
      return 1;
    }

    if (selectedState) {
      attachMemoryMapMetadata(*module, *selectedState);
    } else if (*inputFormat == NativeBinaryInputFormat::Pe) {
      notdec::bin2llvm::NativeProgramState memoryState(*peBinary);
      attachMemoryMapMetadata(*module, memoryState);
    } else {
      notdec::bin2llvm::NativeProgramState memoryState(*binary);
      attachMemoryMapMetadata(*module, memoryState);
    }
    if (!attachDefaultAbiMetadata(*module, options->SpecOptions, *archSpec)) {
      return 1;
    }

    std::set<std::string> preservedFunctions;
    std::vector<notdec::bin2llvm::NativeFunctionPointerSlot>
        functionPointerSlots;
    if (selectedState && addressResolver) {
      // The resolver only records relocated slots whose target is a known
      // non-glue internal function, so runtime glue (_start, frame_dummy,
      // __do_global_dtors_aux, ...) stays numeric: a symbolic initializer
      // would keep its body alive and add register residue that the
      // earlier stage deliberately dropped.
      for (const auto &[slot, slotInfo] :
           addressResolver->relocatedInternalFunctionSlots()) {
        std::string targetName = slotInfo.Name;
        if (!renamedEntryResolverName.empty() &&
            targetName == renamedEntryResolverName) {
          targetName = renamedEntryName;
        }
        functionPointerSlots.push_back(
            {slot, selectedState->pointerSize(), targetName,
             slotInfo.IsRelroImmutable});
        preservedFunctions.insert(targetName);
      }
    }
    // Record the slot facts on the module; the IR keeps its lifted
    // absolute-address form and the promotion matcher reads this metadata.
    notdec::bin2llvm::attachNativeFunctionPointerMetadata(*module,
                                                          functionPointerSlots);

    if (llvm::verifyModule(*module, &llvm::errs())) {
      std::cerr << "module verification failed\n";
      return 1;
    }
    std::vector<notdec::bin2llvm::NativeFunctionIdentity> functionIdentities;
    if (selectedState && addressResolver) {
      for (const auto &[entry, info] :
           addressResolver->internalFunctions()) {
        const notdec::bin2llvm::NativeFunction *function =
            selectedState->functionAt(entry);
        if (function == nullptr) {
          continue;
        }
        functionIdentities.push_back({info.Name, function->Name, entry});
      }
    }

    attachPreservedFunctionsMetadata(*module, preservedFunctions);
    notdec::bin2llvm::NativePipelineContext pipeline{*module, config};
    pipeline.State = selectedState.get();
    pipeline.AddressResolver =
        addressResolver ? &*addressResolver : nullptr;
    pipeline.FunctionIdentities = std::move(functionIdentities);
    pipeline.PreservedFunctions = std::move(preservedFunctions);
    pipeline.OutputPath = options->OutputPath;
    pipeline.DumpStagesDir = options->DumpStagesDir;
    pipeline.DumpStagesBitcode = options->DumpStageBitcode;
    pipeline.PrintSummary = options->PrintRegisterSSASummary;
    std::string pipelineError;
    if (!notdec::bin2llvm::runNativePipeline(pipeline, pipelineError)) {
      std::cerr << "pipeline failed: " << pipelineError << '\n';
      return 1;
    }
    if (!writeManifestIfRequested(*options, config)) {
      return 1;
    }
    if (!options->RegisterSSAWarningPath.empty() &&
        !writeRegisterSSAWarnings(pipeline.EliminationSummary,
                                  options->RegisterSSAWarningPath)) {
      return 1;
    }
    if (options->PrintRegisterSSASummary) {
      reportRemainingUnknownValues(*module, pipeline.AbiForAllFunctions);
    }
    if (!options->MetricsJsonPath.empty() &&
        !writeMetricsJson(*module, options->MetricsJsonPath,
                          options->ElfPath, config,
                          pipeline.AbiForAllFunctions)) {
      return 1;
    }

    return writeModule(*module, options->OutputPath);
  } catch (const ghidra::LowlevelError &error) {
    std::cerr << "libsla error: " << error.explain << '\n';
    return 1;
  } catch (const std::exception &error) {
    std::cerr << "error: " << error.what() << '\n';
    return 1;
  }
}
