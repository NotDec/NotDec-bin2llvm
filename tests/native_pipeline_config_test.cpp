#include "notdec-bin2llvm/core/NativePipelineSpec.h"
#include "notdec-bin2llvm/core/NativePipeline.h"
#include "notdec-bin2llvm/abi/NativeAbi.h"

#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <unistd.h>

namespace {

using namespace notdec::bin2llvm;

bool expect(bool Condition, const std::string &Message) {
  if (!Condition) {
    std::cerr << "FAIL: " << Message << '\n';
  }
  return Condition;
}

std::string makeTempDir() {
  std::filesystem::path Dir = std::filesystem::temp_directory_path() /
                               ("notdec-config-test-" +
                                std::to_string(static_cast<long>(::getpid())));
  std::filesystem::create_directories(Dir);
  return Dir.string();
}

void writeFile(const std::string &Path, const std::string &Text) {
  std::ofstream Output(Path);
  Output << Text;
}

std::optional<NativeConfig> parseText(const std::string &Text,
                                      const std::string &ConfigPath,
                                      std::string &Error) {
  return parseNativeConfig(Text, ConfigPath, NativePipelineInput::Binary,
                           Error);
}

std::string printConfig(const NativeConfig &Config) {
  std::string Text;
  llvm::raw_string_ostream Stream(Text);
  printNativeConfig(Config, Stream);
  Stream.flush();
  return Text;
}

bool contains(const std::string &Text, const std::string &Needle) {
  return Text.find(Needle) != std::string::npos;
}

llvm::GlobalVariable *addTestRegisterGlobal(llvm::Module &Module,
                                            llvm::StringRef Name) {
  llvm::LLVMContext &Context = Module.getContext();
  auto *Global = new llvm::GlobalVariable(
      Module, llvm::Type::getInt64Ty(Context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, Name);
  llvm::Metadata *Fields[] = {
      llvm::MDString::get(Context, "space=register"),
      llvm::MDString::get(Context, "offset=0"),
      llvm::MDString::get(Context, "size=8"),
      llvm::MDString::get(Context, "name=" + Name.str()),
  };
  Global->setMetadata("notdec.register", llvm::MDNode::get(Context, Fields));
  return Global;
}

void attachTestAbiRaxOutput(llvm::Module &Module) {
  NativeAbiSpec Abi;
  Abi.PrototypeName = "pipeline_config_test";
  Abi.StackPointerRegister = "RSP";
  Abi.StackPointerSpace = "register";
  for (const char *Name : {"RDI"}) {
    NativeAbiParamEntry Input;
    Input.MinSize = 1;
    Input.MaxSize = 8;
    Input.Storage.Kind = NativeAbiStorageKind::Register;
    Input.Storage.Name = Name;
    Abi.Inputs.push_back(Input);
  }
  NativeAbiParamEntry Output;
  Output.MinSize = 1;
  Output.MaxSize = 8;
  Output.Storage.Kind = NativeAbiStorageKind::Register;
  Output.Storage.Name = "RAX";
  Abi.Outputs.push_back(Output);
  NativeAbiEffect Killed;
  Killed.Kind = NativeAbiEffectKind::KilledByCall;
  Killed.Storage.Kind = NativeAbiStorageKind::Register;
  Killed.Storage.Name = "RAX";
  Abi.Effects.push_back(Killed);
  attachNativeAbiMetadata(Module, Abi);
}

std::string sha256File(const std::string &Path) {
  llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> Buffer =
      llvm::MemoryBuffer::getFile(Path);
  if (!Buffer) {
    return {};
  }
  llvm::SHA256 Hash;
  Hash.update((*Buffer)->getBuffer());
  return llvm::toHex(Hash.final(), /*LowerCase=*/true);
}

bool sameRegisterSlots(const std::vector<NativeRegisterSlotSpec> &Lhs,
                       const std::vector<NativeRegisterSlotSpec> &Rhs) {
  if (Lhs.size() != Rhs.size()) {
    return false;
  }
  for (size_t I = 0; I < Lhs.size(); ++I) {
    if (Lhs[I].Register != Rhs[I].Register || Lhs[I].Width != Rhs[I].Width) {
      return false;
    }
  }
  return true;
}

bool samePrototype(const NativeExternalPrototype &Lhs,
                   const NativeExternalPrototype &Rhs) {
  return Lhs.FixedArgs == Rhs.FixedArgs && Lhs.VarArg == Rhs.VarArg &&
         Lhs.NoReturn == Rhs.NoReturn &&
         Lhs.MaxReturnRegisters == Rhs.MaxReturnRegisters &&
         Lhs.TypedParams == Rhs.TypedParams &&
         Lhs.TypedReturn == Rhs.TypedReturn && Lhs.MaxArgs == Rhs.MaxArgs &&
         sameRegisterSlots(Lhs.ReturnSlots, Rhs.ReturnSlots) &&
         Lhs.CallingConvention == Rhs.CallingConvention &&
         sameRegisterSlots(Lhs.ParamSlots, Rhs.ParamSlots);
}

bool testRoundTrip(const std::string &Dir) {
  bool Ok = true;
  std::string Path = Dir + "/roundtrip.json";
  std::string Text = R"({
    "schema_version": 1,
    "pipeline": [
      {"stage": "instcombine", "options": {"early_cse": true}},
      {"stage": "local-register-ssa", "options": {
        "ignored_registers": ["RSP"]}},
      {"stage": "register-interface-rewrite", "options": {
        "ignored_registers": ["RSP"]}}
    ],
    "functions": [
      {"select": {"name": "foo"}, "pin": true,
       "attributes": {"noreturn": true, "memory": "read"}}
    ]
  })";
  std::string Error;
  auto First = parseText(Text, Path, Error);
  if (!expect(First.has_value(), "roundtrip config parses: " + Error)) {
    return false;
  }
  std::string Printed = printConfig(*First);
  auto Second = parseText(Printed, Path, Error);
  if (!expect(Second.has_value(), "printed config re-parses: " + Error)) {
    return false;
  }
  Ok &= expect(printConfig(*Second) == Printed,
               "print/parse/print is stable");
  Ok &= expect(Second->Functions.size() == 1, "functions survive roundtrip");
  Ok &= expect(Second->Functions[0].Pin, "pin survives roundtrip");
  Ok &= expect(Second->Functions[0].Attributes.Memory &&
                   *Second->Functions[0].Attributes.Memory == "read",
               "memory attribute survives roundtrip");
  return Ok;
}

bool testErrors(const std::string &Dir) {
  bool Ok = true;
  std::string Path = Dir + "/bad.json";
  std::string Error;
  auto expectError = [&](const std::string &Text,
                         const std::string &Needle,
                         const std::string &Label) {
    Error.clear();
    auto Parsed = parseText(Text, Path, Error);
    return expect(!Parsed.has_value() && contains(Error, Needle),
                  Label + " (got: " + Error + ")");
  };

  Ok &= expectError(R"({"pipeline": []})", "schema_version",
                    "missing schema_version");
  Ok &= expectError(R"({"schema_version": 2, "pipeline": []})",
                    "unsupported version", "unsupported schema_version");
  Ok &= expectError(
      R"({"schema_version": 1, "pipeline": [{"stage": "nope"}]})",
      "unknown stage", "unknown stage");
  Ok &= expectError(
      R"({"schema_version": 1, "pipeline": [{"stage": "instcombine", "options": {"early_cse": 1}}]})",
      "early_cse", "type error is attributed to the option");
  Ok &= expectError(
      R"({"schema_version": 1, "pipeline": [{"stage": "instcombine", "options": {"early_cse_typo": true}}]})",
      "unknown key", "unknown option key");
  Ok &= expectError(
      R"({"schema_version": 1, "pipeline": [{"stage": "final-cleanup"}, {"stage": "final-cleanup"}]})",
      "not repeatable", "duplicate non-repeatable stage");
  Ok &= expectError(
      R"({"schema_version": 1, "pipeline": [{"stage": "ir-override", "options": {"file": "missing.ll"}}]})",
      "file not found", "missing override file");
  Ok &= expectError(
      R"({"schema_version": 1, "pipeline": [], "functions": [{"select": {}}]})",
      "at least one of", "empty selector");
  Ok &= expectError(
      R"({"schema_version": 1, "pipeline": [], "functions": [{"select": {"name": "f"}}]})",
      "needs at least one", "function entry without pin/attributes");
  Ok &= expectError(
      R"({"schema_version": 1, "pipeline": [{"stage": "final-cleanup", "options": {"global_dce": "yes"}}]})",
      "global_dce", "bad global_dce value");
  Ok &= expectError(R"({"schema_version": 1, "pipeline": [], "bogus": 1})",
                    "unknown key", "unknown top-level key");
  return Ok;
}

bool testPaths(const std::string &Dir) {
  bool Ok = true;
  writeFile(Dir + "/protos.json", "{\"prototypes\": []}\n");
  std::string Path = Dir + "/paths.json";
  std::string Text = R"({
    "schema_version": 1,
    "pipeline": [
      {"stage": "local-register-ssa", "options": {
        "external_prototypes": "protos.json"}}
    ]
  })";
  std::string Error;
  auto Config = parseText(Text, Path, Error);
  if (!expect(Config.has_value(), "path config parses: " + Error)) {
    return false;
  }
  const NativeLocalRegisterSSAConfig &LocalSsa =
      Config->Pipeline[0].LocalRegisterSSA;
  Ok &= expect(LocalSsa.ExternalPrototypes == "protos.json",
               "raw path is preserved for printing");
  Ok &= expect(LocalSsa.ResolvedExternalPrototypes ==
                   (std::filesystem::path(Dir) / "protos.json").string(),
               "external prototype path resolves next to the config");
  return Ok;
}

bool testSelectorRequiresAddressFormat(const std::string &Dir) {
  std::string Path = Dir + "/selector.json";
  std::string Error;
  auto Parsed = parseText(
      R"({"schema_version": 1, "pipeline": [],
          "functions": [{"select": {"address": "zzz"}, "pin": true}]})",
      Path, Error);
  return expect(!Parsed.has_value() && contains(Error, "address"),
                "bad address string is rejected");
}

bool parsePrototypeObject(const std::string &Text,
                          NativeExternalPrototypeMap &Prototypes,
                          std::string &Error) {
  auto Parsed = llvm::json::parse(Text);
  if (!Parsed) {
    Error = llvm::toString(Parsed.takeError());
    return false;
  }
  const llvm::json::Object *Object = Parsed->getAsObject();
  if (Object == nullptr) {
    Error = "expected object";
    return false;
  }
  return parseNativeExternalPrototypesObject(*Object, Prototypes, Error);
}

bool testExternalPrototypeFields() {
  bool Ok = true;
  std::string Error;
  NativeExternalPrototypeMap Prototypes;
  Ok &= expect(
      parsePrototypeObject(
          R"({"foo": {"fixed_args": 2, "calling_convention": "sysv",
                      "param_slots": [{"register": "RDI", "width": 64},
                                      "RSI"],
                      "returns": [{"register": "RAX", "width": 64}]}})",
          Prototypes, Error),
      "calling_convention/param_slots parse: " + Error);
  if (!Prototypes.empty()) {
    const NativeExternalPrototype &Foo = Prototypes.at("foo");
    Ok &= expect(Foo.CallingConvention == "sysv",
                 "calling_convention is stored");
    Ok &= expect(Foo.ParamSlots.size() == 2,
                 "param_slots count is parsed");
    if (Foo.ParamSlots.size() == 2) {
      Ok &= expect(Foo.ParamSlots[0].Register == "RDI" &&
                       Foo.ParamSlots[0].Width == 64,
                   "param slot object is parsed");
      Ok &= expect(Foo.ParamSlots[1].Register == "RSI" &&
                       Foo.ParamSlots[1].Width == 0,
                   "param slot string alias is parsed");
    }
    Ok &= expect(Foo.ReturnSlots.size() == 1,
                 "return_slots still parse");
  } else {
    Ok = false;
  }

  for (const char *Convention :
       {"sysv", "cdecl", "stdcall", "fastcall", "win64", ""}) {
    NativeExternalPrototypeMap Accepted;
    Error.clear();
    std::string Text = "{\"f\": {\"calling_convention\": \"" +
                       std::string(Convention) + "\"}}";
    Ok &= expect(parsePrototypeObject(Text, Accepted, Error),
                 std::string("calling_convention accepts ") + Convention +
                     " (got: " + Error + ")");
  }

  NativeExternalPrototypeMap Rejected;
  Error.clear();
  bool Parsed = parsePrototypeObject(
      R"({"f": {"calling_convention": "pascal"}})", Rejected, Error);
  Ok &= expect(!Parsed && contains(Error, "calling_convention"),
               "unknown calling_convention is rejected (got: " + Error + ")");
  return Ok;
}

bool testThreeStageExternalPrototypePaths(const std::string &Dir) {
  bool Ok = true;
  writeFile(Dir + "/local-protos.json",
            "{\"local\": {\"fixed_args\": 1, \"noreturn\": true}}\n");
  writeFile(Dir + "/demand-protos.json",
            "{\"demand\": {\"fixed_args\": 2}}\n");
  writeFile(Dir + "/rewrite-protos.json",
            "{\"rewrite\": {\"fixed_args\": 3}}\n");
  std::string Path = Dir + "/three-stages.json";
  std::string Text = R"({
    "schema_version": 1,
    "pipeline": [
      {"stage": "local-register-ssa", "options": {
        "external_prototypes": "local-protos.json"}},
      {"stage": "register-demand-analysis", "options": {
        "external_prototypes": "demand-protos.json"}},
      {"stage": "register-interface-rewrite", "options": {
        "external_prototypes": "rewrite-protos.json"}}
    ]
  })";
  std::string Error;
  auto Config = parseText(Text, Path, Error);
  if (!expect(Config.has_value(), "three-stage paths parse: " + Error)) {
    return false;
  }
  const std::string ExpectedLocal =
      (std::filesystem::path(Dir) / "local-protos.json").string();
  const std::string ExpectedDemand =
      (std::filesystem::path(Dir) / "demand-protos.json").string();
  const std::string ExpectedRewrite =
      (std::filesystem::path(Dir) / "rewrite-protos.json").string();
  const NativeLocalRegisterSSAConfig &Local =
      Config->Pipeline[0].LocalRegisterSSA;
  const NativeRegisterDemandConfig &Demand =
      Config->Pipeline[1].RegisterDemand;
  const NativeRegisterInterfaceRewriteConfig &Rewrite =
      Config->Pipeline[2].RegisterInterfaceRewrite;
  Ok &= expect(Local.ResolvedExternalPrototypes == ExpectedLocal,
               "local-register-ssa path resolves next to the config");
  Ok &= expect(Demand.ResolvedExternalPrototypes == ExpectedDemand,
               "register-demand-analysis path resolves next to the config");
  Ok &= expect(Rewrite.ResolvedExternalPrototypes == ExpectedRewrite,
               "register-interface-rewrite path resolves next to the config");
  Ok &= expect(!Local.ExternalPrototypesSha256.empty() &&
                   !Demand.ExternalPrototypesSha256.empty() &&
                   !Rewrite.ExternalPrototypesSha256.empty(),
               "all three stages record the external prototype sha256");

  llvm::json::Object Manifest = nativeConfigManifest(*Config);
  const llvm::json::Array *Files = Manifest.getArray("files");
  Ok &= expect(Files != nullptr && Files->size() == 3,
               "manifest records all three external prototype files");
  if (Files != nullptr && Files->size() == 3) {
    auto checkFile = [&](size_t Index, const std::string &ExpectedPath,
                         const std::string &ExpectedSha) {
      const llvm::json::Object *File = (*Files)[Index].getAsObject();
      if (File == nullptr) {
        return expect(false, "manifest file entry is an object");
      }
      std::optional<llvm::StringRef> Role = File->getString("role");
      std::optional<llvm::StringRef> FilePath = File->getString("path");
      std::optional<llvm::StringRef> Sha = File->getString("sha256");
      return expect(Role && *Role == "external_prototypes",
                    "manifest role is external_prototypes") &&
             expect(FilePath && *FilePath == ExpectedPath,
                    "manifest records the resolved path") &&
             expect(Sha && *Sha == ExpectedSha,
                    "manifest records the stage sha256");
    };
    Ok &= checkFile(0, ExpectedLocal, Local.ExternalPrototypesSha256);
    Ok &= checkFile(1, ExpectedDemand, Demand.ExternalPrototypesSha256);
    Ok &= checkFile(2, ExpectedRewrite, Rewrite.ExternalPrototypesSha256);
  }

  llvm::LLVMContext Context;
  llvm::Module Module("config-metadata", Context);
  attachNativeConfigMetadata(Module, *Config);
  llvm::NamedMDNode *Node = Module.getNamedMetadata("notdec.config");
  Ok &= expect(Node != nullptr, "!notdec.config metadata is attached");
  if (Node != nullptr) {
    Ok &= expect(Node->getNumOperands() == 4,
                 "metadata records all three external prototype files");
  }
  return Ok;
}

bool testInlinePrototypesAndCallsites(const std::string &Dir) {
  bool Ok = true;
  std::string Path = Dir + "/inline.json";
  std::string Error;
  std::string Text = R"({
    "schema_version": 1,
    "pipeline": [],
    "external_prototypes": {
      "interr": {"fixed_args": 1, "noreturn": true,
                 "max_return_registers": 0},
      "weird": {"fixed_args": 1, "calling_convention": "win64",
                "param_slots": [{"register": "RCX", "width": 64}],
                "returns": [{"register": "RAX", "width": 64}]}
    },
    "functions": [
      {"name": "FUN_1", "abi": "external",
       "attributes": {"noreturn": false}}
    ],
    "callsites": [
      {"caller": "FUN_2", "callee": "FUN_3", "block": "bb_2",
       "occurrence": 1, "vararg_int_args": 0, "vararg_float_args": 2},
      {"caller": "FUN_4", "block": "bb_4", "indirect": true,
       "params": [{"register": "RDI", "width": 64}],
       "returns": [], "noreturn": false}
    ]
  })";
  auto Config = parseText(Text, Path, Error);
  if (!expect(Config.has_value(), "inline hints config parses: " + Error)) {
    return false;
  }
  Ok &= expect(Config->InlineExternalPrototypes.has_value(),
               "top-level external_prototypes is stored inline");
  if (Config->InlineExternalPrototypes) {
    const NativeExternalPrototypeMap &Prototypes =
        *Config->InlineExternalPrototypes;
    Ok &= expect(Prototypes.size() == 2, "inline prototype map is complete");
    Ok &= expect(Prototypes.count("interr") == 1 &&
                     Prototypes.at("interr").NoReturn,
                 "inline noreturn prototype is parsed");
    Ok &= expect(Prototypes.count("weird") == 1 &&
                     Prototypes.at("weird").CallingConvention == "win64" &&
                     Prototypes.at("weird").ParamSlots.size() == 1,
                 "inline calling_convention/param_slots are parsed");
  }
  Ok &= expect(Config->Functions.size() == 1,
               "functions[] entry is parsed");
  if (!Config->Functions.empty()) {
    Ok &= expect(Config->Functions[0].Select.Name == "FUN_1",
                 "functions[].name is a shorthand for select.name");
    Ok &= expect(Config->Functions[0].AbiConvention ==
                     NativeFunctionConfig::Abi::External,
                 "functions[].abi still parses with name shorthand");
  }
  Ok &= expect(Config->Callsites.size() == 2, "callsites[] is parsed");
  if (Config->Callsites.size() == 2) {
    const NativeCallsiteHint &VarArg = Config->Callsites[0];
    Ok &= expect(VarArg.Caller == "FUN_2" && VarArg.Callee == "FUN_3" &&
                     VarArg.Block == "bb_2" && VarArg.Occurrence == 1,
                 "vararg callsite identity is parsed");
    Ok &= expect(VarArg.VarArgIntArgs.has_value() &&
                     *VarArg.VarArgIntArgs == 0 &&
                     VarArg.VarArgFloatArgs.has_value() &&
                     *VarArg.VarArgFloatArgs == 2,
                 "vararg_int_args/vararg_float_args are parsed");
    const NativeCallsiteHint &Indirect = Config->Callsites[1];
    Ok &= expect(Indirect.Indirect && Indirect.Caller == "FUN_4",
                 "indirect callsite flag is parsed");
    Ok &= expect(Indirect.Params.has_value() &&
                     Indirect.Params->size() == 1 &&
                     (*Indirect.Params)[0].Register == "RDI",
                 "indirect callsite params are parsed");
    Ok &= expect(Indirect.Returns.has_value() && Indirect.Returns->empty(),
                 "explicit empty returns array is preserved");
    Ok &= expect(Indirect.NoReturn.has_value() && !*Indirect.NoReturn,
                 "callsite noreturn=false is preserved");
  }

  std::string Printed = printConfig(*Config);
  auto Reparsed = parseText(Printed, Path, Error);
  Ok &= expect(Reparsed.has_value(),
               "printed inline hints config re-parses: " + Error);
  if (Reparsed) {
    Ok &= expect(printConfig(*Reparsed) == Printed,
                 "inline hints print/parse/print is stable");
    Ok &= expect(Reparsed->Callsites.size() == 2,
                 "callsites survive roundtrip");
    Ok &= expect(Reparsed->InlineExternalPrototypes.has_value() &&
                     Reparsed->InlineExternalPrototypes->size() == 2,
                 "inline prototypes survive roundtrip");
  }
  return Ok;
}

bool testSemanticHintsMerge(const std::string &Dir) {
  bool Ok = true;
  writeFile(Dir + "/hint-protos.json",
            "{\"qfree\": {\"fixed_args\": 1, "
            "\"max_return_registers\": 0}}\n");
  std::string HintsPath = Dir + "/hints.json";
  writeFile(HintsPath, R"({
    "external_prototypes": {
      "interr": {"fixed_args": 1, "noreturn": true,
                 "max_return_registers": 0}
    },
    "functions": [
      {"name": "FUN_28e570",
       "signature": {"params": [{"register": "RDI", "width": 64}],
                     "returns": []}}
    ],
    "callsites": [
      {"caller": "FUN_2ce490", "callee": "FUN_4f650",
       "block": "bb_2ce4c8", "occurrence": 0,
       "vararg_int_args": 0, "vararg_float_args": 0}
    ]
  })");
  std::string ConfigPath = Dir + "/base-with-inline.json";
  std::string Error;
  auto Config = parseText(
      R"({"schema_version": 1, "pipeline": [],
          "external_prototypes": {"existing": {"fixed_args": 0}}})",
      ConfigPath, Error);
  if (!expect(Config.has_value(), "base config parses: " + Error)) {
    return false;
  }
  if (!expect(loadNativeSemanticHintsIntoConfig(HintsPath, *Config, Error),
              "semantic hints load: " + Error)) {
    return false;
  }
  Ok &= expect(Config->InlineExternalPrototypes.has_value() &&
                   Config->InlineExternalPrototypes->size() == 2,
               "hint prototypes merge with existing inline prototypes");
  if (Config->InlineExternalPrototypes) {
    Ok &= expect(Config->InlineExternalPrototypes->count("existing") == 1,
                 "existing inline prototype survives merge");
    Ok &= expect(Config->InlineExternalPrototypes->count("interr") == 1 &&
                     Config->InlineExternalPrototypes->at("interr").NoReturn,
                 "hint noreturn prototype is merged");
  }
  Ok &= expect(Config->Functions.size() == 1,
               "hint functions are merged");
  if (!Config->Functions.empty()) {
    Ok &= expect(Config->Functions[0].Select.Name == "FUN_28e570",
                 "hint function name shorthand is merged");
    Ok &= expect(Config->Functions[0].Signature.has_value(),
                 "hint function signature is merged");
  }
  Ok &= expect(Config->Callsites.size() == 1,
               "hint callsites are merged");
  if (!Config->Callsites.empty()) {
    Ok &= expect(Config->Callsites[0].Caller == "FUN_2ce490" &&
                     Config->Callsites[0].Callee == "FUN_4f650" &&
                     Config->Callsites[0].VarArgIntArgs.has_value() &&
                     *Config->Callsites[0].VarArgIntArgs == 0,
                 "hint vararg callsite fields are merged");
  }

  std::string PathHints = Dir + "/hints-path.json";
  writeFile(PathHints,
            R"({"external_prototypes": "hint-protos.json"})");
  NativeConfig PathConfig;
  Error.clear();
  if (!expect(loadNativeSemanticHintsIntoConfig(PathHints, PathConfig, Error),
              "path-form external_prototypes loads: " + Error)) {
    return false;
  }
  Ok &= expect(PathConfig.InlineExternalPrototypes.has_value() &&
                   PathConfig.InlineExternalPrototypes->count("qfree") == 1,
               "external_prototypes string path is read and merged");
  return Ok;
}

bool testFuncOccurrenceHints(const std::string &Dir) {
  bool Ok = true;
  std::string Path = Dir + "/func-occurrence.json";
  std::string Error;
  std::string Text = R"({
    "schema_version": 1,
    "pipeline": [],
    "callsites": [
      {"caller": "FUN_A", "callee": "av_log", "block": "renamed_bb",
       "occurrence": 2, "func_occurrence": 3, "vararg_int_args": 1}
    ]
  })";
  auto Config = parseText(Text, Path, Error);
  if (!expect(Config.has_value(), "func_occurrence config parses: " + Error)) {
    return false;
  }
  Ok &= expect(Config->Callsites.size() == 1,
               "func_occurrence callsite is parsed");
  if (!Config->Callsites.empty()) {
    const NativeCallsiteHint &Hint = Config->Callsites[0];
    Ok &= expect(Hint.FuncOccurrence.has_value() &&
                     *Hint.FuncOccurrence == 3,
                 "func_occurrence value is stored");
    Ok &= expect(Hint.Occurrence == 2 &&
                     Hint.VarArgIntArgs.has_value() &&
                     *Hint.VarArgIntArgs == 1,
                 "other callsite fields coexist with func_occurrence");
  }
  std::string Printed = printConfig(*Config);
  Ok &= expect(contains(Printed, "\"func_occurrence\": 3"),
               "printed config includes func_occurrence");
  auto Reparsed = parseText(Printed, Path, Error);
  if (!expect(Reparsed.has_value(),
              "printed func_occurrence config re-parses: " + Error)) {
    return false;
  }
  Ok &= expect(printConfig(*Reparsed) == Printed,
               "func_occurrence print/parse/print is stable");
  Ok &= expect(Reparsed->Callsites.size() == 1 &&
                   Reparsed->Callsites[0].FuncOccurrence.has_value() &&
                   *Reparsed->Callsites[0].FuncOccurrence == 3,
               "func_occurrence survives roundtrip");

  auto expectBadFuncOccurrence = [&](const std::string &Value,
                                     const std::string &Label) {
    std::string BadText =
        R"({"schema_version": 1, "pipeline": [], "callsites": [
            {"caller": "F", "callee": "G", "func_occurrence": )" +
        Value + "}]}";
    Error.clear();
    auto Parsed = parseText(BadText, Path, Error);
    return expect(!Parsed.has_value() && contains(Error, "func_occurrence"),
                  Label + " (got: " + Error + ")");
  };
  Ok &= expectBadFuncOccurrence("-1", "negative func_occurrence is rejected");
  Ok &= expectBadFuncOccurrence("\"1\"",
                                "string func_occurrence is rejected");
  Ok &= expectBadFuncOccurrence("1.5",
                                "fractional func_occurrence is rejected");
  Error.clear();
  {
    std::string OverflowText =
        R"({"schema_version": 1, "pipeline": [], "callsites": [
            {"caller": "F", "callee": "G", "func_occurrence": 4294967296}]})";
    auto ParsedOverflow = parseText(OverflowText, Path, Error);
    Ok &= expect(
        !ParsedOverflow.has_value() &&
            contains(Error, "func_occurrence") &&
            contains(Error, "expected unsigned 32-bit integer"),
        "func_occurrence over unsigned max is rejected (got: " + Error + ")");
  }

  std::string HintsPath = Dir + "/func-occurrence-hints.json";
  writeFile(HintsPath, R"({
    "callsites": [
      {"caller": "FUN_HINT", "callee": "av_tx_init", "block": "bb_hint",
       "occurrence": 1, "func_occurrence": 7, "params": ["RDI"]}
    ]
  })");
  NativeConfig MergeConfig;
  Error.clear();
  if (!expect(loadNativeSemanticHintsIntoConfig(HintsPath, MergeConfig,
                                                Error),
              "func_occurrence semantic hints load: " + Error)) {
    return false;
  }
  Ok &= expect(MergeConfig.Callsites.size() == 1 &&
                   MergeConfig.Callsites[0].FuncOccurrence.has_value() &&
                   *MergeConfig.Callsites[0].FuncOccurrence == 7 &&
                   MergeConfig.Callsites[0].Occurrence == 1,
               "func_occurrence is merged from semantic hints");
  return Ok;
}

bool testSemanticHintsExternalPrototypesArray(const std::string &Dir) {
  bool Ok = true;
  const std::string LibAPath = Dir + "/lib_a.json";
  const std::string LibBPath = Dir + "/lib_b.json";
  writeFile(LibAPath, R"({
    "sym_a": {"fixed_args": 1, "noreturn": true},
    "sym_b": {"fixed_args": 1},
    "sym_shared": {"fixed_args": 1}
  })");
  writeFile(LibBPath, R"({
    "sym_b": {"fixed_args": 2},
    "sym_shared": {"fixed_args": 2}
  })");
  const std::string HintsPath = Dir + "/hints-array.json";
  writeFile(HintsPath, R"({
    "external_prototypes": [
      "lib_a.json",
      "lib_b.json",
      {"sym_b": {"fixed_args": 3},
       "sym_local": {"fixed_args": 4, "noreturn": true}}
    ]
  })");
  NativeConfig Config;
  std::string Error;
  if (!expect(loadNativeSemanticHintsIntoConfig(HintsPath, Config, Error),
              "semantic hints array external_prototypes loads: " + Error)) {
    return false;
  }
  Ok &= expect(Config.InlineExternalPrototypes.has_value(),
               "array external_prototypes populates inline prototypes");
  if (Config.InlineExternalPrototypes) {
    const NativeExternalPrototypeMap &Prototypes =
        *Config.InlineExternalPrototypes;
    Ok &= expect(Prototypes.count("sym_a") == 1 &&
                     Prototypes.at("sym_a").FixedArgs == 1 &&
                     Prototypes.at("sym_a").NoReturn,
                 "first library file contributes its prototypes");
    Ok &= expect(Prototypes.count("sym_shared") == 1 &&
                     Prototypes.at("sym_shared").FixedArgs == 2,
                 "later library file overrides earlier by symbol");
    Ok &= expect(Prototypes.count("sym_b") == 1 &&
                     Prototypes.at("sym_b").FixedArgs == 3,
                 "inline object overrides library files by symbol");
    Ok &= expect(Prototypes.count("sym_local") == 1 &&
                     Prototypes.at("sym_local").FixedArgs == 4 &&
                     Prototypes.at("sym_local").NoReturn,
                 "inline object contributes local prototypes");
  }
  const std::string ExpectedA =
      (std::filesystem::path(Dir) / "lib_a.json").string();
  const std::string ExpectedB =
      (std::filesystem::path(Dir) / "lib_b.json").string();
  Ok &= expect(Config.ExternalPrototypeFiles.size() == 2,
               "array loader records both library files");
  if (Config.ExternalPrototypeFiles.size() == 2) {
    Ok &= expect(Config.ExternalPrototypeFiles[0].first == ExpectedA &&
                     Config.ExternalPrototypeFiles[1].first == ExpectedB,
                 "array loader resolves relative paths against hints dir");
    Ok &= expect(Config.ExternalPrototypeFiles[0].second ==
                         sha256File(LibAPath) &&
                     Config.ExternalPrototypeFiles[1].second ==
                         sha256File(LibBPath),
                 "array loader records each library file sha256");
  }
  llvm::json::Object Manifest = nativeConfigManifest(Config);
  const llvm::json::Array *Files = Manifest.getArray("files");
  Ok &= expect(Files != nullptr && Files->size() == 2,
               "manifest records all library prototype files");
  if (Files != nullptr && Files->size() == 2) {
    auto checkFile = [&](size_t Index, const std::string &ExpectedPath,
                         const std::string &ExpectedSha) {
      const llvm::json::Object *File = (*Files)[Index].getAsObject();
      if (File == nullptr) {
        return expect(false, "manifest file entry is an object");
      }
      std::optional<llvm::StringRef> Role = File->getString("role");
      std::optional<llvm::StringRef> FilePath = File->getString("path");
      std::optional<llvm::StringRef> Sha = File->getString("sha256");
      return expect(Role && *Role == "external_prototypes",
                    "manifest library role is external_prototypes") &&
             expect(FilePath && *FilePath == ExpectedPath,
                    "manifest records the resolved library path") &&
             expect(Sha && *Sha == ExpectedSha,
                    "manifest records the library sha256");
    };
    Ok &= checkFile(0, ExpectedA, sha256File(LibAPath));
    Ok &= checkFile(1, ExpectedB, sha256File(LibBPath));
  }
  return Ok;
}

bool testPipelineConfigExternalPrototypesForms(const std::string &Dir) {
  bool Ok = true;
  const std::string SubDir = Dir + "/sub";
  std::filesystem::create_directories(SubDir);
  const std::string PipeAPath = SubDir + "/pipe_a.json";
  const std::string PipeBPath = SubDir + "/pipe_b.json";
  writeFile(PipeAPath, R"({
    "pipe_shared": {"fixed_args": 1},
    "pipe_only_a": {"noreturn": true}
  })");
  writeFile(PipeBPath, R"({"pipe_shared": {"fixed_args": 2}})");

  // 数组形式：相对路径按 Config.RootPath 解析。
  std::string Error;
  std::string ArrayPath = Dir + "/pipeline-array.json";
  std::string ArrayText = R"({
    "schema_version": 1,
    "root": "sub",
    "pipeline": [],
    "external_prototypes": [
      "pipe_a.json",
      "pipe_b.json",
      {"pipe_shared": {"fixed_args": 3},
       "pipe_inline": {"fixed_args": 4}}
    ]
  })";
  auto ArrayConfig = parseText(ArrayText, ArrayPath, Error);
  if (!expect(ArrayConfig.has_value(),
              "pipeline top-level external_prototypes array parses: " +
                  Error)) {
    return false;
  }
  Ok &= expect(ArrayConfig->InlineExternalPrototypes.has_value(),
               "pipeline array populates inline prototypes");
  if (ArrayConfig->InlineExternalPrototypes) {
    const NativeExternalPrototypeMap &Prototypes =
        *ArrayConfig->InlineExternalPrototypes;
    Ok &= expect(Prototypes.count("pipe_shared") == 1 &&
                     Prototypes.at("pipe_shared").FixedArgs == 3,
                 "pipeline array overlays files then inline object");
    Ok &= expect(Prototypes.count("pipe_only_a") == 1 &&
                     Prototypes.at("pipe_only_a").NoReturn,
                 "pipeline array keeps file-only prototype");
    Ok &= expect(Prototypes.count("pipe_inline") == 1 &&
                     Prototypes.at("pipe_inline").FixedArgs == 4,
                 "pipeline array merges inline prototype");
  }
  const std::string ExpectedPipeA =
      (std::filesystem::path(SubDir) / "pipe_a.json").string();
  const std::string ExpectedPipeB =
      (std::filesystem::path(SubDir) / "pipe_b.json").string();
  Ok &= expect(ArrayConfig->ExternalPrototypeFiles.size() == 2,
               "pipeline array records both prototype files");
  if (ArrayConfig->ExternalPrototypeFiles.size() == 2) {
    Ok &= expect(ArrayConfig->ExternalPrototypeFiles[0].first == ExpectedPipeA &&
                     ArrayConfig->ExternalPrototypeFiles[1].first ==
                         ExpectedPipeB,
                 "pipeline top-level paths resolve against RootPath");
    Ok &= expect(ArrayConfig->ExternalPrototypeFiles[0].second ==
                         sha256File(PipeAPath) &&
                     ArrayConfig->ExternalPrototypeFiles[1].second ==
                         sha256File(PipeBPath),
                 "pipeline array records file sha256");
  }
  llvm::json::Object ArrayManifest = nativeConfigManifest(*ArrayConfig);
  const llvm::json::Array *ArrayFiles =
      ArrayManifest.getArray("files");
  Ok &= expect(ArrayFiles != nullptr && ArrayFiles->size() == 2,
               "pipeline array manifest records both library files");
  if (ArrayFiles != nullptr && ArrayFiles->size() == 2) {
    auto checkFile = [&](size_t Index, const std::string &ExpectedPath,
                         const std::string &ExpectedSha) {
      const llvm::json::Object *File = (*ArrayFiles)[Index].getAsObject();
      if (File == nullptr) {
        return expect(false, "manifest file entry is an object");
      }
      std::optional<llvm::StringRef> Role = File->getString("role");
      std::optional<llvm::StringRef> FilePath = File->getString("path");
      std::optional<llvm::StringRef> Sha = File->getString("sha256");
      return expect(Role && *Role == "external_prototypes",
                    "pipeline manifest role is external_prototypes") &&
             expect(FilePath && *FilePath == ExpectedPath,
                    "pipeline manifest path is resolved") &&
             expect(Sha && *Sha == ExpectedSha,
                    "pipeline manifest sha256 matches file");
    };
    Ok &= checkFile(0, ExpectedPipeA, sha256File(PipeAPath));
    Ok &= checkFile(1, ExpectedPipeB, sha256File(PipeBPath));
  }

  // 与 stage 原型文件重名时去重登记，且 !notdec.config 同步登记。
  std::string DedupePath = Dir + "/pipeline-dedupe.json";
  std::string DedupeText = R"({
    "schema_version": 1,
    "root": "sub",
    "pipeline": [
      {"stage": "local-register-ssa", "options": {
        "external_prototypes": "pipe_a.json"}}
    ],
    "external_prototypes": ["pipe_a.json", "pipe_b.json"]
  })";
  Error.clear();
  auto DedupeConfig = parseText(DedupeText, DedupePath, Error);
  if (!expect(DedupeConfig.has_value(),
              "pipeline with stage + top-level prototypes parses: " + Error)) {
    return false;
  }
  llvm::json::Object DedupeManifest = nativeConfigManifest(*DedupeConfig);
  const llvm::json::Array *DedupeFiles =
      DedupeManifest.getArray("files");
  Ok &= expect(DedupeFiles != nullptr && DedupeFiles->size() == 2,
               "manifest deduplicates top-level and stage prototype file");
  llvm::LLVMContext DedupeContext;
  llvm::Module DedupeModule("dedupe-metadata", DedupeContext);
  attachNativeConfigMetadata(DedupeModule, *DedupeConfig);
  llvm::NamedMDNode *DedupeNode =
      DedupeModule.getNamedMetadata("notdec.config");
  Ok &= expect(DedupeNode != nullptr && DedupeNode->getNumOperands() == 3,
               "metadata deduplicates top-level and stage prototype file");

  // 字符串形式。
  std::string StringPath = Dir + "/pipeline-string.json";
  std::string StringText = R"({
    "schema_version": 1,
    "root": "sub",
    "pipeline": [],
    "external_prototypes": "pipe_a.json"
  })";
  Error.clear();
  auto StringConfig = parseText(StringText, StringPath, Error);
  if (!expect(StringConfig.has_value(),
              "pipeline top-level external_prototypes string parses: " +
                  Error)) {
    return false;
  }
  Ok &= expect(StringConfig->InlineExternalPrototypes.has_value() &&
                   StringConfig->InlineExternalPrototypes->count("pipe_only_a") ==
                       1 &&
                   StringConfig->InlineExternalPrototypes->at("pipe_only_a")
                       .NoReturn &&
                   StringConfig->InlineExternalPrototypes->count("pipe_shared") ==
                       1 &&
                   StringConfig->InlineExternalPrototypes->at("pipe_shared")
                           .FixedArgs == 1,
               "pipeline string form loads and merges prototypes");
  Ok &= expect(StringConfig->ExternalPrototypeFiles.size() == 1 &&
                   StringConfig->ExternalPrototypeFiles[0].first ==
                       ExpectedPipeA &&
                   StringConfig->ExternalPrototypeFiles[0].second ==
                       sha256File(PipeAPath),
               "pipeline string form records resolved path and sha256");
  return Ok;
}

bool testExternalPrototypeFileAndSemanticHintsOverlay(const std::string &Dir) {
  bool Ok = true;
  const std::string Lib1Path = Dir + "/overlay-lib1.json";
  const std::string Lib2Path = Dir + "/overlay-lib2.json";
  writeFile(Lib1Path, R"({
    "overlay_sym": {"fixed_args": 1},
    "lib_only": {"fixed_args": 2}
  })");
  writeFile(Lib2Path, R"({
    "overlay_sym": {"fixed_args": 5}
  })");
  NativeConfig Config;
  std::string Error;
  if (!expect(loadNativeExternalPrototypesFileIntoConfig(Lib1Path, Config,
                                                         Error),
              "first external prototypes file loads: " + Error)) {
    return false;
  }
  if (!expect(loadNativeExternalPrototypesFileIntoConfig(Lib2Path, Config,
                                                         Error),
              "second external prototypes file loads: " + Error)) {
    return false;
  }
  Ok &= expect(Config.InlineExternalPrototypes.has_value(),
               "file loader populates inline prototypes");
  if (Config.InlineExternalPrototypes) {
    const NativeExternalPrototypeMap &Prototypes =
        *Config.InlineExternalPrototypes;
    Ok &= expect(Prototypes.count("overlay_sym") == 1 &&
                     Prototypes.at("overlay_sym").FixedArgs == 5,
                 "later library file overrides earlier symbol");
    Ok &= expect(Prototypes.count("lib_only") == 1 &&
                     Prototypes.at("lib_only").FixedArgs == 2,
                 "earlier library-only symbol survives merge");
  }
  Ok &= expect(Config.ExternalPrototypeFiles.size() == 2 &&
                   Config.ExternalPrototypeFiles[0].first == Lib1Path &&
                   Config.ExternalPrototypeFiles[1].first == Lib2Path,
               "file loader records library paths in load order");

  const std::string HintsPath = Dir + "/overlay-hints.json";
  writeFile(HintsPath, R"({
    "external_prototypes": {
      "overlay_sym": {"fixed_args": 9, "noreturn": true}
    }
  })");
  Error.clear();
  if (!expect(loadNativeSemanticHintsIntoConfig(HintsPath, Config, Error),
              "overlay semantic hints load: " + Error)) {
    return false;
  }
  Ok &= expect(Config.InlineExternalPrototypes.has_value(),
               "hint overlay keeps inline prototypes");
  if (Config.InlineExternalPrototypes) {
    const NativeExternalPrototypeMap &Prototypes =
        *Config.InlineExternalPrototypes;
    Ok &= expect(Prototypes.count("overlay_sym") == 1 &&
                     Prototypes.at("overlay_sym").FixedArgs == 9 &&
                     Prototypes.at("overlay_sym").NoReturn,
                 "semantic hints override a single library symbol");
    Ok &= expect(Prototypes.count("lib_only") == 1 &&
                     Prototypes.at("lib_only").FixedArgs == 2,
                 "semantic hints keep other library prototypes");
  }
  Ok &= expect(Config.ExternalPrototypeFiles.size() == 2,
               "inline semantic hints do not add prototype files");
  llvm::json::Object Manifest = nativeConfigManifest(Config);
  const llvm::json::Array *Files = Manifest.getArray("files");
  Ok &= expect(Files != nullptr && Files->size() == 2,
               "manifest keeps both library files after hint overlay");
  if (Files != nullptr && Files->size() == 2) {
    auto checkFile = [&](size_t Index, const std::string &ExpectedPath,
                         const std::string &ExpectedSha) {
      const llvm::json::Object *File = (*Files)[Index].getAsObject();
      if (File == nullptr) {
        return expect(false, "manifest file entry is an object");
      }
      std::optional<llvm::StringRef> FilePath = File->getString("path");
      std::optional<llvm::StringRef> Sha = File->getString("sha256");
      return expect(FilePath && *FilePath == ExpectedPath,
                    "manifest records library path after hint overlay") &&
             expect(Sha && *Sha == ExpectedSha,
                    "manifest records library sha256 after hint overlay");
    };
    Ok &= checkFile(0, Lib1Path, sha256File(Lib1Path));
    Ok &= checkFile(1, Lib2Path, sha256File(Lib2Path));
  }
  return Ok;
}

bool testBuiltinPrototypeOverlayAndExplicitOnly(const std::string &Dir) {
  bool Ok = true;
  const std::string LibAPath = Dir + "/builtin-overlay-a.json";
  const std::string LibBPath = Dir + "/builtin-overlay-b.json";
  writeFile(LibAPath, R"({
    "printf": {"fixed_args": 3, "noreturn": true, "return": "void"}
  })");
  writeFile(LibBPath, R"({
    "printf": {"fixed_args": 1, "vararg": true, "return": "i32"}
  })");
  const NativeExternalPrototype *DefaultPrintf =
      lookupNativeExternalPrototype(defaultNativeExternalPrototypes(),
                                    "printf");
  if (!expect(DefaultPrintf != nullptr, "default table contains printf")) {
    return false;
  }

  std::string Error;
  auto ExplicitA = loadNativeExternalPrototypesFileJson(LibAPath, Error);
  Ok &= expect(ExplicitA.has_value(),
               "explicit file loader reads file A: " + Error);
  if (ExplicitA) {
    Ok &= expect(ExplicitA->size() == 1 &&
                     ExplicitA->count("printf") == 1,
                 "explicit file loader returns only declared file entries");
    Ok &= expect(!ExplicitA->count("strlen") && !ExplicitA->count("malloc"),
                 "explicit file loader does not prefill built-in defaults");
    const NativeExternalPrototype *Printf =
        lookupNativeExternalPrototype(*ExplicitA, "printf");
    Ok &= expect(Printf != nullptr && Printf->FixedArgs == 3 &&
                     Printf->NoReturn && !Printf->TypedReturn.has_value(),
                 "file A overrides printf with a custom prototype");
  }
  Error.clear();
  auto ExplicitB = loadNativeExternalPrototypesFileJson(LibBPath, Error);
  Ok &= expect(ExplicitB.has_value(),
               "explicit file loader reads file B: " + Error);
  if (ExplicitB) {
    const NativeExternalPrototype *Printf =
        lookupNativeExternalPrototype(*ExplicitB, "printf");
    Ok &= expect(ExplicitB->size() == 1 && Printf != nullptr &&
                     samePrototype(*Printf, *DefaultPrintf),
                 "file B explicitly restores the default printf prototype");
    Ok &= expect(!ExplicitB->count("strlen") && !ExplicitB->count("malloc"),
                 "explicit file loader keeps unmentioned built-ins out");
  }

  Error.clear();
  auto Legacy = loadNativeExternalPrototypesJson(LibBPath, Error);
  Ok &= expect(Legacy.has_value(),
               "legacy file loader reads file B: " + Error);
  if (Legacy) {
    const NativeExternalPrototype *Printf =
        lookupNativeExternalPrototype(*Legacy, "printf");
    Ok &= expect(Printf != nullptr && samePrototype(*Printf, *DefaultPrintf),
                 "legacy loader keeps default table plus explicit entries");
    Ok &= expect(Legacy->count("strlen") == 1 && Legacy->count("malloc") == 1,
                 "legacy loader still includes built-in defaults");
  }

  NativeConfig Config;
  Error.clear();
  if (!expect(loadNativeExternalPrototypesFileIntoConfig(LibAPath, Config,
                                                         Error),
              "overlay file A loads into config: " + Error)) {
    return false;
  }
  Ok &= expect(Config.InlineExternalPrototypes.has_value() &&
                   Config.InlineExternalPrototypes->size() == 1 &&
                   Config.InlineExternalPrototypes->count("printf") == 1,
               "file A contributes only its explicit printf entry");
  if (Config.InlineExternalPrototypes) {
    const NativeExternalPrototype *Printf =
        lookupNativeExternalPrototype(*Config.InlineExternalPrototypes,
                                      "printf");
    Ok &= expect(Printf != nullptr && Printf->FixedArgs == 3 &&
                     Printf->NoReturn && !Printf->TypedReturn.has_value(),
                 "file A custom printf is visible in inline prototypes");
    Ok &= expect(!Config.InlineExternalPrototypes->count("strlen") &&
                     !Config.InlineExternalPrototypes->count("malloc"),
                 "unmentioned built-ins stay out of inline prototypes");
  }
  Error.clear();
  if (!expect(loadNativeExternalPrototypesFileIntoConfig(LibBPath, Config,
                                                         Error),
              "overlay file B loads into config: " + Error)) {
    return false;
  }
  Ok &= expect(Config.InlineExternalPrototypes.has_value() &&
                   Config.InlineExternalPrototypes->size() == 1 &&
                   Config.InlineExternalPrototypes->count("printf") == 1,
               "file B overlays file A without adding unmentioned built-ins");
  if (Config.InlineExternalPrototypes) {
    const NativeExternalPrototype *Printf =
        lookupNativeExternalPrototype(*Config.InlineExternalPrototypes,
                                      "printf");
    Ok &= expect(Printf != nullptr &&
                     samePrototype(*Printf, *DefaultPrintf),
                 "file B strictly overrides file A and restores default printf");
    Ok &= expect(!Config.InlineExternalPrototypes->count("strlen") &&
                     !Config.InlineExternalPrototypes->count("malloc"),
                 "unmentioned built-ins remain absent after file B");
  }

  const std::string HintsPath = Dir + "/builtin-overlay-hints.json";
  writeFile(HintsPath, R"({
    "external_prototypes": [
      "builtin-overlay-a.json",
      "builtin-overlay-b.json"
    ]
  })");
  NativeConfig HintsConfig;
  Error.clear();
  if (!expect(loadNativeSemanticHintsIntoConfig(HintsPath, HintsConfig,
                                                Error),
              "builtin overlay hints load: " + Error)) {
    return false;
  }
  Ok &= expect(HintsConfig.InlineExternalPrototypes.has_value() &&
                   HintsConfig.InlineExternalPrototypes->size() == 1 &&
                   HintsConfig.InlineExternalPrototypes->count("printf") == 1,
               "semantic hints array overlays files without built-in defaults");
  if (HintsConfig.InlineExternalPrototypes) {
    const NativeExternalPrototype *Printf =
        lookupNativeExternalPrototype(*HintsConfig.InlineExternalPrototypes,
                                      "printf");
    Ok &= expect(Printf != nullptr &&
                     samePrototype(*Printf, *DefaultPrintf),
                 "semantic hints array restores default printf from file B");
    Ok &= expect(!HintsConfig.InlineExternalPrototypes->count("strlen") &&
                     !HintsConfig.InlineExternalPrototypes->count("malloc"),
                 "semantic hints array excludes unmentioned built-ins");
  }
  return Ok;
}

bool testConfigMutationAtomicity(const std::string &Dir) {
  bool Ok = true;
  const std::string BaseLibPath = Dir + "/atomic-base-lib.json";
  const std::string OkLibPath = Dir + "/atomic-ok-lib.json";
  writeFile(BaseLibPath, R"({"atomic_base": {"fixed_args": 2}})");
  writeFile(OkLibPath, R"({"atomic_loaded": {"fixed_args": 1}})");
  const std::string BasePath = Dir + "/atomic-base.json";
  std::string Error;
  auto Base = parseText(R"({
    "schema_version": 1,
    "pipeline": [
      {"stage": "local-register-ssa", "options": {
        "external_prototypes": "atomic-base-lib.json"}}
    ],
    "external_prototypes": ["atomic-base-lib.json"],
    "functions": [{"name": "FUN_EXISTING", "abi": "external"}],
    "callsites": [
      {"caller": "FUN_EXISTING", "callee": "FUN_CALLEE", "occurrence": 0}
    ]
  })",
                         BasePath, Error);
  if (!expect(Base.has_value(),
              "atomicity base config parses: " + Error)) {
    return false;
  }
  const NativeConfig Snapshot = *Base;
  Ok &= expect(Snapshot.InlineExternalPrototypes.has_value() &&
                   Snapshot.InlineExternalPrototypes->count("atomic_base") == 1 &&
                   Snapshot.ExternalPrototypeFiles.size() == 1 &&
                   Snapshot.Functions.size() == 1 &&
                   Snapshot.Callsites.size() == 1,
               "atomicity base config has prototypes, files, functions, callsites");

  auto expectUnchanged = [&](const NativeConfig &Before,
                             const NativeConfig &After,
                             const std::string &Label) {
    bool Same = Before.SchemaVersion == After.SchemaVersion &&
                Before.SourcePath == After.SourcePath &&
                Before.RootPath == After.RootPath &&
                Before.ExternalPrototypeFiles ==
                    After.ExternalPrototypeFiles &&
                Before.Functions.size() == After.Functions.size() &&
                Before.Callsites.size() == After.Callsites.size() &&
                printConfig(Before) == printConfig(After);
    return expect(Same, Label);
  };

  const std::string MissingHintsPath =
      Dir + "/atomic-hints-missing-lib.json";
  writeFile(MissingHintsPath, R"({
    "external_prototypes": ["atomic-ok-lib.json", "missing.json"]
  })");
  {
    NativeConfig Config = Snapshot;
    Error.clear();
    bool Loaded =
        loadNativeSemanticHintsIntoConfig(MissingHintsPath, Config, Error);
    Ok &= expect(!Loaded && contains(Error, "external_prototypes[1]") &&
                     contains(Error, "missing.json"),
                 "hints with missing second prototype file is rejected (got: " +
                     Error + ")");
    Ok &= expectUnchanged(
        Snapshot, Config,
        "failed hints external_prototypes leaves config entirely unchanged");
  }

  const std::string BadFunctionsPath =
      Dir + "/atomic-hints-bad-functions.json";
  writeFile(BadFunctionsPath, R"({
    "external_prototypes": ["atomic-ok-lib.json"],
    "functions": [{"name": "FUN_BAD", "abi": "bogus"}]
  })");
  {
    NativeConfig Config = Snapshot;
    Error.clear();
    bool Loaded =
        loadNativeSemanticHintsIntoConfig(BadFunctionsPath, Config, Error);
    Ok &= expect(!Loaded && contains(Error, "abi"),
                 "hints with invalid functions is rejected (got: " + Error +
                     ")");
    Ok &= expectUnchanged(
        Snapshot, Config,
        "failed hints functions leaves config entirely unchanged");
  }

  const std::string BadCallsitesPath =
      Dir + "/atomic-hints-bad-callsites.json";
  writeFile(BadCallsitesPath, R"({
    "external_prototypes": ["atomic-ok-lib.json"],
    "functions": [{"name": "FUN_NEW", "abi": "external"}],
    "callsites": [
      {"caller": "FUN_NEW", "callee": "FUN_CALLEE", "stack_arg_bytes": 3}
    ]
  })");
  {
    NativeConfig Config = Snapshot;
    Error.clear();
    bool Loaded =
        loadNativeSemanticHintsIntoConfig(BadCallsitesPath, Config, Error);
    Ok &= expect(!Loaded && contains(Error, "stack_arg_bytes"),
                 "hints with invalid callsites is rejected (got: " + Error +
                     ")");
    Ok &= expectUnchanged(
        Snapshot, Config,
        "failed hints callsites leaves config, prototypes, and functions "
        "unchanged");
  }

  const std::string MissingLibPath = Dir + "/atomic-missing-lib.json";
  {
    NativeConfig Config = Snapshot;
    Error.clear();
    bool Loaded =
        loadNativeExternalPrototypesFileIntoConfig(MissingLibPath, Config,
                                                   Error);
    Ok &= expect(!Loaded && contains(Error, "atomic-missing-lib.json"),
                 "missing prototype file is rejected (got: " + Error + ")");
    Ok &= expectUnchanged(
        Snapshot, Config,
        "failed external prototype file load leaves config unchanged");
  }

  const std::string BadLibPath = Dir + "/atomic-bad-lib.json";
  writeFile(BadLibPath, R"({"bad": {"calling_convention": "bogus"}})");
  {
    NativeConfig Config = Snapshot;
    Error.clear();
    bool Loaded = loadNativeExternalPrototypesFileIntoConfig(BadLibPath,
                                                             Config, Error);
    Ok &= expect(!Loaded && contains(Error, "calling_convention"),
                 "malformed prototype file is rejected (got: " + Error + ")");
    Ok &= expectUnchanged(
        Snapshot, Config,
        "malformed external prototype file leaves config unchanged");
  }
  return Ok;
}

bool testEmptyExternalPrototypesArray(const std::string &Dir) {
  bool Ok = true;
  std::string Error;
  const std::string ConfigPath = Dir + "/empty-prototypes-array.json";
  auto Config = parseText(
      R"({"schema_version": 1, "pipeline": [],
          "external_prototypes": []})",
      ConfigPath, Error);
  Ok &= expect(Config.has_value(),
               "empty external_prototypes array parses: " + Error);
  if (Config) {
    Ok &= expect(Config->InlineExternalPrototypes.has_value() &&
                     Config->InlineExternalPrototypes->empty(),
                 "empty external_prototypes array yields empty inline map");
    Ok &= expect(Config->ExternalPrototypeFiles.empty(),
                 "empty external_prototypes array records no files");
  }

  NativeConfig HintsConfig;
  NativeExternalPrototype Keep;
  Keep.FixedArgs = 1;
  HintsConfig.InlineExternalPrototypes.emplace();
  (*HintsConfig.InlineExternalPrototypes)["keep"] = Keep;
  HintsConfig.ExternalPrototypeFiles.emplace_back("/keep/protos.json",
                                                  "deadbeef");
  const std::string HintsPath = Dir + "/empty-prototypes-array-hints.json";
  writeFile(HintsPath, R"({"external_prototypes": []})");
  Error.clear();
  bool Loaded =
      loadNativeSemanticHintsIntoConfig(HintsPath, HintsConfig, Error);
  Ok &= expect(Loaded,
               "empty external_prototypes array in hints loads: " + Error);
  Ok &= expect(HintsConfig.InlineExternalPrototypes.has_value() &&
                   HintsConfig.InlineExternalPrototypes->size() == 1 &&
                   HintsConfig.InlineExternalPrototypes->count("keep") == 1,
               "empty hints external_prototypes array keeps inline prototypes");
  Ok &= expect(HintsConfig.ExternalPrototypeFiles.size() == 1 &&
                   HintsConfig.ExternalPrototypeFiles[0].first ==
                       "/keep/protos.json",
               "empty hints external_prototypes array keeps loaded files");
  return Ok;
}

bool testExternalPrototypesValueErrors(const std::string &Dir) {
  bool Ok = true;
  auto expectHintsError = [&](const std::string &Text,
                              const std::string &Needle,
                              const std::string &Label) {
    std::string HintsPath = Dir + "/bad-hints.json";
    writeFile(HintsPath, Text);
    NativeConfig Config;
    std::string Error;
    bool Loaded = loadNativeSemanticHintsIntoConfig(HintsPath, Config, Error);
    return expect(!Loaded && contains(Error, HintsPath) &&
                      contains(Error, Needle),
                  Label + " (got: " + Error + ")");
  };
  Ok &= expectHintsError(
      R"({"external_prototypes": [123]})",
      "external_prototypes[0]: expected object or string path",
      "integer array element is rejected with index prefix");
  Ok &= expectHintsError(
      R"({"external_prototypes": [["lib_a.json"]]})",
      "external_prototypes[0]: expected object or string path",
      "nested array element is rejected with index prefix");
  Ok &= expectHintsError(
      R"({"external_prototypes": ""})",
      "external_prototypes: expected non-empty string path",
      "empty direct string path is rejected");
  Ok &= expectHintsError(
      R"({"external_prototypes": ["lib_a.json", ""]})",
      "external_prototypes[1]: expected non-empty string path",
      "empty array string path is rejected with index prefix");
  Ok &= expectHintsError(
      R"({"external_prototypes": "missing-lib.json"})",
      "external_prototypes: failed to read",
      "missing direct prototype file is rejected");
  Ok &= expectHintsError(
      R"({"external_prototypes": ["missing-lib.json"]})",
      "external_prototypes[0]: failed to read",
      "missing array prototype file is rejected with index prefix");
  Ok &= expectHintsError(
      R"({"external_prototypes": 42})",
      "external_prototypes: expected object, string path, or array",
      "wrong external_prototypes type is rejected");
  Ok &= expectHintsError(
      R"({"external_prototypes": [{"sym": {"calling_convention": "pascal"}}]})",
      "external_prototypes[0]: sym:",
      "invalid inline object in array keeps index prefix");

  auto expectPipelineError = [&](const std::string &Text,
                                 const std::string &Needle,
                                 const std::string &Label) {
    std::string ConfigPath = Dir + "/bad-pipeline-protos.json";
    std::string Error;
    auto Parsed = parseText(Text, ConfigPath, Error);
    return expect(!Parsed.has_value() && contains(Error, Needle),
                  Label + " (got: " + Error + ")");
  };
  Ok &= expectPipelineError(
      R"({"schema_version": 1, "pipeline": [], "external_prototypes": 123})",
      "external_prototypes: expected object, string path, or array",
      "pipeline wrong external_prototypes type is rejected");
  Ok &= expectPipelineError(
      R"({"schema_version": 1, "pipeline": [], "external_prototypes": [1]})",
      "external_prototypes[0]: expected object or string path",
      "pipeline integer array element is rejected");
  Ok &= expectPipelineError(
      R"({"schema_version": 1, "pipeline": [], "external_prototypes": [[]]})",
      "external_prototypes[0]: expected object or string path",
      "pipeline nested array element is rejected");
  Ok &= expectPipelineError(
      R"({"schema_version": 1, "pipeline": [], "external_prototypes": ""})",
      "external_prototypes: expected non-empty string path",
      "pipeline empty string path is rejected");
  Ok &= expectPipelineError(
      R"({"schema_version": 1, "pipeline": [],
          "external_prototypes": "missing-lib.json"})",
      "external_prototypes: failed to read",
      "pipeline missing prototype file is rejected");

  NativeConfig MissingConfig;
  std::string FileError;
  Ok &= expect(
      !loadNativeExternalPrototypesFileIntoConfig("", MissingConfig, FileError) &&
          contains(FileError, "external_prototypes"),
      "empty CLI prototype path is rejected (got: " + FileError + ")");
  FileError.clear();
  const std::string MissingPath = Dir + "/missing-cli-lib.json";
  Ok &= expect(
      !loadNativeExternalPrototypesFileIntoConfig(MissingPath, MissingConfig,
                                                  FileError) &&
          contains(FileError, MissingPath),
      "missing CLI prototype file is rejected with path (got: " + FileError +
          ")");
  Ok &= expect(!MissingConfig.InlineExternalPrototypes.has_value() &&
                   MissingConfig.ExternalPrototypeFiles.empty(),
               "failed CLI prototype load leaves config unchanged");
  return Ok;
}

bool testPreservesHints(const std::string &Dir) {
  bool Ok = true;
  std::string Path = Dir + "/preserves.json";
  std::string Error;
  std::string Text = R"({
    "schema_version": 1,
    "pipeline": [],
    "functions": [
      {"name": "notdec_native_foo",
       "signature": {"params": ["RDI"], "returns": ["RAX"]},
       "preserves": ["R10", {"register": "R11", "width": 32}]}
    ],
    "callsites": [
      {"caller": "FUN_2", "callee": "FUN_3", "block": "bb",
       "occurrence": 0,
       "returns": ["RAX"],
       "preserves": ["R10", {"register": "R11", "width": 32}]},
      {"caller": "FUN_4", "callee": "FUN_5", "block": "bb",
       "occurrence": 0,
       "preserves": ["R10"]}
    ]
  })";
  auto Config = parseText(Text, Path, Error);
  if (!expect(Config.has_value(), "preserves config parses: " + Error)) {
    return false;
  }
  Ok &= expect(Config->Callsites.size() == 2, "preserves callsites parsed");
  if (Config->Callsites.size() == 2) {
    const auto &Preserves = Config->Callsites[0].Preserves;
    Ok &= expect(Preserves.has_value() && Preserves->size() == 2 &&
                     (*Preserves)[0].Register == "R10" &&
                     (*Preserves)[0].Width == 0 &&
                     (*Preserves)[1].Register == "R11" &&
                     (*Preserves)[1].Width == 32,
                 "callsite preserves string/object forms parsed");
    Ok &= expect(Config->Callsites[1].Preserves.has_value() &&
                     Config->Callsites[1].Preserves->size() == 1,
                 "callsite preserves without returns parsed");
  }
  Ok &= expect(Config->Functions.size() == 1 &&
                   Config->Functions[0].Preserves.has_value() &&
                   Config->Functions[0].Preserves->size() == 2 &&
                   (*Config->Functions[0].Preserves)[0].Register == "R10" &&
                   (*Config->Functions[0].Preserves)[1].Width == 32,
               "function-level preserves parsed");
  std::string Printed = printConfig(*Config);
  Ok &= expect(contains(Printed, "\"preserves\""),
               "printed config contains preserves");
  auto Reparsed = parseText(Printed, Path, Error);
  if (!expect(Reparsed.has_value(),
              "printed preserves config re-parses: " + Error)) {
    return false;
  }
  Ok &= expect(printConfig(*Reparsed) == Printed,
               "preserves print/parse/print is stable");
  Ok &= expect(Reparsed->Callsites.size() == 2 &&
                   Reparsed->Callsites[0].Preserves.has_value() &&
                   Reparsed->Callsites[0].Preserves->size() == 2 &&
                   (*Reparsed->Callsites[0].Preserves)[1].Width == 32 &&
                   Reparsed->Functions.size() == 1 &&
                   Reparsed->Functions[0].Preserves.has_value() &&
                   Reparsed->Functions[0].Preserves->size() == 2,
               "preserves survives roundtrip");

  auto expectParseError = [&](const std::string &BadText,
                              const std::string &Needle,
                              const std::string &Label) {
    Error.clear();
    auto Parsed = parseText(BadText, Path, Error);
    return expect(!Parsed.has_value() && contains(Error, Needle),
                  Label + " (got: " + Error + ")");
  };
  Ok &= expectParseError(
      R"({"schema_version": 1, "pipeline": [], "callsites": [
          {"caller": "F", "callee": "G", "returns": ["RAX"],
           "preserves": ["RAX"]}]})",
      "callsites[0].preserves: conflicts with returns on register 'RAX'",
      "callsite preserves/returns same register conflict rejected");
  Ok &= expectParseError(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"name": "notdec_native_foo",
           "signature": {"returns": ["RAX"]},
           "preserves": ["RAX"]}]})",
      "functions[0].preserves: conflicts with returns on register 'RAX'",
      "function preserves/signature return same register conflict rejected");
  Ok &= expectParseError(
      R"({"schema_version": 1, "pipeline": [], "callsites": [
          {"caller": "F", "callee": "G", "returns": ["z0"],
           "preserves": ["q0"]}]})",
      "callsites[0].preserves: conflicts with returns on register 'q0'",
      "AArch64 q0/z0 family conflict rejected");
  for (const char *BadRegister : {"RSP", "FS_OFFSET", "ZF", "af",
                                  "tpidr_el0", "spl"}) {
    std::string CallText =
        R"({"schema_version": 1, "pipeline": [], "callsites": [
            {"caller": "F", "callee": "G", "preserves": [")" +
        std::string(BadRegister) + R"("]}]})";
    Ok &= expectParseError(
        CallText, "forbidden register",
        std::string("callsite preserves forbidden register ") + BadRegister);
    std::string FunctionText =
        R"({"schema_version": 1, "pipeline": [], "functions": [
            {"name": "notdec_native_foo", "preserves": [")" +
        std::string(BadRegister) + R"("]}]})";
    Ok &= expectParseError(
        FunctionText, "forbidden register",
        std::string("function preserves forbidden register ") + BadRegister);
  }

  // 已定义内部函数禁止声明级 preserves：applyFunctionClaims fail-closed。
  llvm::LLVMContext Context;
  llvm::Module Module("preserves-defined-internal", Context);
  llvm::Function *Defined = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(Context), {}, false),
      llvm::GlobalValue::InternalLinkage, "notdec_native_foo", Module);
  llvm::BasicBlock *Entry =
      llvm::BasicBlock::Create(Context, "entry", Defined);
  llvm::ReturnInst::Create(Context, Entry);
  auto DefinedConfig = parseText(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"name": "notdec_native_foo", "preserves": ["R10"]}]})",
      Path, Error);
  if (!expect(DefinedConfig.has_value(),
              "defined internal preserves config parses: " + Error)) {
    return false;
  }
  NativePipelineContext Pipeline{Module, *DefinedConfig};
  bool Ran = runNativePipeline(Pipeline, Error);
  Ok &= expect(!Ran && contains(Error, "only supported on declarations"),
               "defined internal function preserves rejected (got: " + Error +
                   ")");
  return Ok;
}

bool testPreservesPipelineConflictValidation(const std::string &Dir) {
  bool Ok = true;
  auto runCase = [&](const std::string &Text, const std::string &Needle,
                     const std::string &Label) {
    llvm::LLVMContext Context;
    llvm::Module Module("preserves-pipeline-conflict", Context);
    for (const char *Name : {"RAX", "R10", "RDI", "RSP", "RBX", "RBP"}) {
      (void)addTestRegisterGlobal(Module, Name);
    }
    attachTestAbiRaxOutput(Module);
    (void)llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(Context), {}, false),
        llvm::GlobalValue::ExternalLinkage, "ext_target", Module);
    std::string LocalError;
    auto Config = parseText(Text, Dir + "/conflict.json", LocalError);
    if (!expect(Config.has_value(), Label + " config parses: " + LocalError)) {
      return false;
    }
    NativePipelineContext Pipeline{Module, *Config};
    bool Ran = runNativePipeline(Pipeline, LocalError);
    return expect(!Ran && contains(LocalError, Needle),
                  Label + " (got: " + LocalError + ")");
  };

  Ok &= runCase(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"select": {"name": "ext_target"}, "signature": {"returns": ["RAX"]}},
          {"select": {"name": "ext_target"}, "preserves": ["RAX"]}]})",
      "functions[1].preserves: conflicts with returns on register 'RAX'",
      "signature then preserves across functions[] entries rejected");
  Ok &= runCase(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"select": {"name": "ext_target"}, "preserves": ["RAX"]},
          {"select": {"name": "ext_target"}, "signature": {"returns": ["RAX"]}}]})",
      "functions[1].signature: conflicts with returns on register 'RAX'",
      "preserves then signature across functions[] entries rejected");
  Ok &= runCase(
      R"({"schema_version": 1, "pipeline": [],
          "external_prototypes": {"ext_target": {"return": "i64"}},
          "functions": [
            {"select": {"name": "ext_target"}, "preserves": ["RAX"]}]})",
      "functions[0].preserves: conflicts with returns on register 'RAX'",
      "functions[].preserves conflicts with TypedReturn rejected");
  Ok &= runCase(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"select": {"name": "ext_target"}, "signature": {"returns": ["RAX"]}}],
          "callsites": [
            {"caller": "caller_fn", "callee": "ext_target", "block": "entry",
             "occurrence": 0, "preserves": ["RAX"]}]})",
      "callsites[0].preserves: conflicts with returns on register 'RAX'",
      "callsite preserves conflicts with callee signature returns rejected");
  Ok &= runCase(
      R"({"schema_version": 1, "pipeline": [],
          "external_prototypes": {
            "ext_target": {"returns": [{"register": "RAX", "width": 64}]}},
          "callsites": [
            {"caller": "caller_fn", "callee": "ext_target", "block": "entry",
             "occurrence": 0, "preserves": ["RAX"]}]})",
      "callsites[0].preserves: conflicts with returns on register 'RAX'",
      "callsite preserves conflicts with callee prototype returns rejected");
  return Ok;
}

bool testStageExternalPrototypesPreservesConflict(const std::string &Dir) {
  bool Ok = true;
  const std::string PrototypePath = Dir + "/stage-conflict-protos.json";
  writeFile(PrototypePath, "{\"foo\": {\"return\": \"i64\"}}\n");
  for (const char *StageName : {"local-register-ssa",
                                "register-demand-analysis",
                                "register-interface-rewrite"}) {
    llvm::LLVMContext Context;
    llvm::Module Module("stage-prototypes-preserves-conflict", Context);
    for (const char *Name : {"RAX", "R10", "RDI", "RSP", "RBX", "RBP"}) {
      (void)addTestRegisterGlobal(Module, Name);
    }
    attachTestAbiRaxOutput(Module);
    (void)llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(Context), {}, false),
        llvm::GlobalValue::ExternalLinkage, "foo", Module);
    std::string ConfigText =
        std::string("{\"schema_version\": 1, \"pipeline\": [{\"stage\": \"") +
        StageName +
        "\", \"options\": {\"external_prototypes\": "
        "\"stage-conflict-protos.json\"}}], \"functions\": [{\"select\": "
        "{\"name\": \"foo\"}, \"preserves\": [\"RAX\"]}]}";
    std::string Error;
    auto Config = parseText(ConfigText, Dir + "/stage-conflict.json", Error);
    if (!expect(Config.has_value(),
                std::string(StageName) + " stage config parses: " + Error)) {
      Ok = false;
      continue;
    }
    NativePipelineContext Pipeline{Module, *Config};
    bool Ran = runNativePipeline(Pipeline, Error);
    Ok &= expect(
        !Ran && contains(Error,
                         "functions[0].preserves: conflicts with returns on "
                         "register 'RAX'"),
        std::string(StageName) +
            " stage prototype preserves conflict rejected (got: " + Error +
            ")");
  }
  return Ok;
}

bool testPartialSignaturePins(const std::string &Dir) {
  bool Ok = true;
  const std::string Path = Dir + "/partial-signature.json";
  std::string Error;

  auto ReturnsOnly = parseText(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"name": "notdec_native_foo",
           "signature": {"returns": []}}]})",
      Path, Error);
  if (!expect(ReturnsOnly.has_value(),
              "returns-only signature parses: " + Error)) {
    return false;
  }
  const NativeSignaturePin &ReturnsPin =
      ReturnsOnly->Functions[0].Signature.value();
  Ok &= expect(!ReturnsPin.Params.has_value(),
               "returns-only signature leaves Params unset");
  Ok &= expect(ReturnsPin.Returns.has_value() &&
                   ReturnsPin.Returns->empty(),
               "returns-only signature preserves explicit empty Returns");
  const std::string ReturnsPrinted = printConfig(*ReturnsOnly);
  Ok &= expect(contains(ReturnsPrinted, "\"returns\": []") &&
                   !contains(ReturnsPrinted, "\"params\""),
               "returns-only signature prints returns only");
  auto ReturnsReparsed = parseText(ReturnsPrinted, Path, Error);
  if (!expect(ReturnsReparsed.has_value(),
              "printed returns-only signature re-parses: " + Error)) {
    return false;
  }
  Ok &= expect(printConfig(*ReturnsReparsed) == ReturnsPrinted &&
                   !ReturnsReparsed->Functions[0].Signature->Params.has_value() &&
                   ReturnsReparsed->Functions[0].Signature->Returns.has_value() &&
                   ReturnsReparsed->Functions[0].Signature->Returns->empty(),
               "returns-only signature roundtrips without inventing params");

  auto ParamsOnly = parseText(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"name": "notdec_native_foo",
           "signature": {"params": ["RDI"]}}]})",
      Path, Error);
  if (!expect(ParamsOnly.has_value(),
              "params-only signature parses: " + Error)) {
    return false;
  }
  const NativeSignaturePin &ParamsPin =
      ParamsOnly->Functions[0].Signature.value();
  Ok &= expect(ParamsPin.Params.has_value() &&
                   ParamsPin.Params->size() == 1 &&
                   (*ParamsPin.Params)[0].Register == "RDI",
               "params-only signature parses params array");
  Ok &= expect(!ParamsPin.Returns.has_value(),
               "params-only signature leaves Returns unset");
  const std::string ParamsPrinted = printConfig(*ParamsOnly);
  Ok &= expect(contains(ParamsPrinted, "\"params\"") &&
                   !contains(ParamsPrinted, "\"returns\""),
               "params-only signature prints params only");
  auto ParamsReparsed = parseText(ParamsPrinted, Path, Error);
  if (!expect(ParamsReparsed.has_value(),
              "printed params-only signature re-parses: " + Error)) {
    return false;
  }
  Ok &= expect(printConfig(*ParamsReparsed) == ParamsPrinted &&
                   ParamsReparsed->Functions[0].Signature->Params.has_value() &&
                   !ParamsReparsed->Functions[0].Signature->Returns.has_value(),
               "params-only signature roundtrips without inventing returns");

  Error.clear();
  auto EmptySignature = parseText(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"name": "notdec_native_foo", "signature": {}}]})",
      Path, Error);
  Ok &= expect(!EmptySignature.has_value() &&
                   contains(Error,
                            "signature needs at least one of params/returns"),
               "empty signature object is rejected (got: " + Error + ")");

  Error.clear();
  auto ReturnsPreservesConflict = parseText(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"name": "notdec_native_foo",
           "signature": {"returns": ["RAX"]},
           "preserves": ["RAX"]}]})",
      Path, Error);
  Ok &= expect(
      !ReturnsPreservesConflict.has_value() &&
          contains(Error,
                   "functions[0].preserves: conflicts with returns on "
                   "register 'RAX'"),
      "returns-only signature still conflicts with preserves (got: " + Error +
          ")");

  Error.clear();
  auto ParamsPreservesCompatible = parseText(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"name": "notdec_native_foo",
           "signature": {"params": ["RDI"]},
           "preserves": ["RAX"]}]})",
      Path, Error);
  Ok &= expect(
      ParamsPreservesCompatible.has_value() &&
          ParamsPreservesCompatible->Functions[0].Preserves.has_value(),
      "params-only signature is compatible with preserves: " + Error);

  // NativePipeline 的跨条目冲突检查同样只在 Returns 钉死时生效：仅 Params
  // 的签名与 preserves 并存不应误报返回冲突。
  llvm::LLVMContext Context;
  llvm::Module Module("partial-signature-pipeline", Context);
  for (const char *Name : {"RAX", "RDI", "RSP"}) {
    (void)addTestRegisterGlobal(Module, Name);
  }
  attachTestAbiRaxOutput(Module);
  (void)llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(Context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "ext_target", Module);
  std::string PipelineError;
  auto PipelineConfig = parseText(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"select": {"name": "ext_target"},
           "signature": {"params": ["RDI"]}},
          {"select": {"name": "ext_target"}, "preserves": ["RAX"]}],
          "callsites": [
            {"caller": "caller_fn", "callee": "ext_target", "block": "entry",
             "occurrence": 0, "preserves": ["RAX"]}]})",
      Path, PipelineError);
  if (!expect(PipelineConfig.has_value(),
              "params-only pipeline config parses: " + PipelineError)) {
    return false;
  }
  NativePipelineContext Pipeline{Module, *PipelineConfig};
  Ok &= expect(runNativePipeline(Pipeline, PipelineError),
               "params-only signature does not conflict with preserves "
               "(got: " + PipelineError + ")");
  return Ok;
}

bool testPartialSignaturePinMergeAndProgrammaticValidation(
    const std::string &Dir) {
  bool Ok = true;
  const std::string Path = Dir + "/partial-signature-merge.json";
  std::string Error;

  auto makeModule = [](llvm::LLVMContext &Context) {
    auto Module = std::make_unique<llvm::Module>("partial-signature-merge",
                                                  Context);
    for (const char *Name : {"RAX", "RDX", "RDI", "RSP"}) {
      (void)addTestRegisterGlobal(*Module, Name);
    }
    attachTestAbiRaxOutput(*Module);
    (void)llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(Context), {}, false),
        llvm::GlobalValue::ExternalLinkage, "ext_target", *Module);
    return Module;
  };

  // 同一函数两条互补 functions[]：先 returns: []，再 params: ["RDI"]；
  // 合并后的 PinnedSignatures 必须同时保留两侧，不能后一条覆盖前一条。
  auto MergeConfig = parseText(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"select": {"name": "ext_target"}, "signature": {"returns": []}},
          {"select": {"name": "ext_target"},
           "signature": {"params": ["RDI"]}}]})",
      Path, Error);
  if (expect(MergeConfig.has_value(),
             "complementary signature config parses: " + Error)) {
    llvm::LLVMContext Context;
    std::unique_ptr<llvm::Module> Module = makeModule(Context);
    NativePipelineContext Pipeline{*Module, *MergeConfig};
    Ok &= expect(runNativePipeline(Pipeline, Error),
                 "complementary signatures merge (got: " + Error + ")");
    auto MergedIt = Pipeline.PinnedSignatures.find("ext_target");
    Ok &= expect(MergedIt != Pipeline.PinnedSignatures.end() &&
                     MergedIt->second.Params.has_value() &&
                     MergedIt->second.Params->size() == 1 &&
                     (*MergedIt->second.Params)[0].Register == "RDI" &&
                     MergedIt->second.Returns.has_value() &&
                     MergedIt->second.Returns->empty(),
                 "complementary signatures did not keep both params and "
                 "returns");
  } else {
    Ok = false;
  }

  // 同一函数先 returns: ["RAX"]、再 params: ["RDI"]、再 preserves: ["RAX"]：
  // 合并后的 Returns 必须继续参与 preserves 冲突检查。
  Error.clear();
  auto ConflictConfig = parseText(
      R"({"schema_version": 1, "pipeline": [], "functions": [
          {"select": {"name": "ext_target"},
           "signature": {"returns": ["RAX"]}},
          {"select": {"name": "ext_target"},
           "signature": {"params": ["RDI"]}},
          {"select": {"name": "ext_target"}, "preserves": ["RAX"]}]})",
      Path, Error);
  if (expect(ConflictConfig.has_value(),
             "merge-then-preserves config parses: " + Error)) {
    llvm::LLVMContext Context;
    std::unique_ptr<llvm::Module> Module = makeModule(Context);
    NativePipelineContext Pipeline{*Module, *ConflictConfig};
    std::string ConflictError;
    bool Ran = runNativePipeline(Pipeline, ConflictError);
    Ok &= expect(
        !Ran &&
            contains(ConflictError,
                     "functions[2].preserves: conflicts with returns on "
                     "register 'RAX'"),
        "merged returns did not conflict with preserves (got: " +
            ConflictError + ")");
  } else {
    Ok = false;
  }

  // 同侧重复声明必须 fail-closed：各侧只在值完全一致时幂等接受。
  auto RunPipelineCase = [&](const std::string &Text,
                             const std::string &Label, std::string &OutError) {
    Error.clear();
    auto Config = parseText(Text, Path, Error);
    if (!expect(Config.has_value(), Label + " config parses: " + Error)) {
      return false;
    }
    llvm::LLVMContext Context;
    std::unique_ptr<llvm::Module> Module = makeModule(Context);
    NativePipelineContext Pipeline{*Module, *Config};
    OutError.clear();
    return runNativePipeline(Pipeline, OutError);
  };

  std::string DuplicateError;
  Ok &= expect(
      !RunPipelineCase(
          R"({"schema_version": 1, "pipeline": [], "functions": [
              {"select": {"name": "ext_target"},
               "signature": {"returns": ["RAX"]}},
              {"select": {"name": "ext_target"},
               "signature": {"returns": ["RDX"]}}]})",
          "duplicate returns conflict", DuplicateError) &&
          contains(DuplicateError,
                   "functions[1].signature.returns: conflicting duplicate "
                   "signature.returns for 'ext_target'"),
      "same-side returns conflict rejected (got: " + DuplicateError + ")");
  Ok &= expect(
      !RunPipelineCase(
          R"({"schema_version": 1, "pipeline": [], "functions": [
              {"select": {"name": "ext_target"},
               "signature": {"params": ["RDI"]}},
              {"select": {"name": "ext_target"},
               "signature": {"params": ["RAX"]}}]})",
          "duplicate params conflict", DuplicateError) &&
          contains(DuplicateError,
                   "functions[1].signature.params: conflicting duplicate "
                   "signature.params for 'ext_target'"),
      "same-side params conflict rejected (got: " + DuplicateError + ")");

  std::string IdempotentError;
  Ok &= expect(
      RunPipelineCase(
          R"({"schema_version": 1, "pipeline": [], "functions": [
              {"select": {"name": "ext_target"},
               "signature": {"params": ["RDI"], "returns": ["RAX"]}},
              {"select": {"name": "ext_target"},
               "signature": {"params": ["RDI"], "returns": ["RAX"]}}]})",
          "identical duplicate signature", IdempotentError),
      "identical same-side duplicate signature accepted (got: " +
          IdempotentError + ")");

  std::string CallsitePreservesError;
  Ok &= expect(
      !RunPipelineCase(
          R"({"schema_version": 1, "pipeline": [], "functions": [
              {"select": {"name": "ext_target"},
               "signature": {"returns": ["RAX"]}},
              {"select": {"name": "ext_target"},
               "signature": {"params": ["RDI"]}}],
              "callsites": [
                {"caller": "caller_fn", "callee": "ext_target",
                 "block": "entry", "occurrence": 0,
                 "preserves": ["RAX"]}]})",
          "merged returns callsite preserves conflict", CallsitePreservesError) &&
          contains(CallsitePreservesError,
                   "callsites[0].preserves: conflicts with returns on "
                   "register 'RAX'"),
      "merged returns conflicts with callsite preserves (got: " +
          CallsitePreservesError + ")");

  // 程序化构造双空 NativeSignaturePin{}：绕过 JSON 解析器后仍必须由
  // applyFunctionClaims 的 validateSignaturePin 拒绝。
  Error.clear();
  llvm::LLVMContext ProgrammaticContext;
  std::unique_ptr<llvm::Module> ProgrammaticModule =
      makeModule(ProgrammaticContext);
  NativeConfig ProgrammaticConfig;
  NativeFunctionConfig Claim;
  Claim.Select.Name = "ext_target";
  Claim.Signature = NativeSignaturePin{};
  ProgrammaticConfig.Functions.push_back(Claim);
  NativePipelineContext ProgrammaticPipeline{*ProgrammaticModule,
                                             ProgrammaticConfig};
  std::string ProgrammaticError;
  Ok &= expect(
      !runNativePipeline(ProgrammaticPipeline, ProgrammaticError) &&
          contains(ProgrammaticError,
                   "functions[0].signature: signature needs at least one of "
                   "params/returns"),
      "programmatic empty signature rejected (got: " + ProgrammaticError +
          ")");
  return Ok;
}

} // namespace

int main() {
  bool Ok = true;
  std::string Dir = makeTempDir();
  Ok &= testRoundTrip(Dir);
  Ok &= testErrors(Dir);
  Ok &= testPaths(Dir);
  Ok &= testSelectorRequiresAddressFormat(Dir);
  Ok &= testExternalPrototypeFields();
  Ok &= testThreeStageExternalPrototypePaths(Dir);
  Ok &= testInlinePrototypesAndCallsites(Dir);
  Ok &= testSemanticHintsMerge(Dir);
  Ok &= testFuncOccurrenceHints(Dir);
  Ok &= testSemanticHintsExternalPrototypesArray(Dir);
  Ok &= testPipelineConfigExternalPrototypesForms(Dir);
  Ok &= testExternalPrototypeFileAndSemanticHintsOverlay(Dir);
  Ok &= testBuiltinPrototypeOverlayAndExplicitOnly(Dir);
  Ok &= testConfigMutationAtomicity(Dir);
  Ok &= testEmptyExternalPrototypesArray(Dir);
  Ok &= testExternalPrototypesValueErrors(Dir);
  Ok &= testPreservesHints(Dir);
  Ok &= testPreservesPipelineConflictValidation(Dir);
  Ok &= testStageExternalPrototypesPreservesConflict(Dir);
  Ok &= testPartialSignaturePins(Dir);
  Ok &= testPartialSignaturePinMergeAndProgrammaticValidation(Dir);
  std::filesystem::remove_all(Dir);
  if (!Ok) {
    return EXIT_FAILURE;
  }
  llvm::outs() << "native pipeline config tests passed\n";
  return EXIT_SUCCESS;
}
