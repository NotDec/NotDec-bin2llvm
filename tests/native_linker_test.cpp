#include "notdec-bin2llvm/link/NativeAddressResolver.h"
#include "notdec-bin2llvm/link/NativeLinkedImage.h"

#include <LIEF/ELF/Binary.hpp>
#include <LIEF/ELF/Parser.hpp>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace notdec::bin2llvm;

bool expectTrue(bool condition, const char *label) {
  if (condition) {
    return true;
  }
  std::cerr << label << '\n';
  return false;
}

bool testResolverPieRules() {
  NativeAddressResolver resolver;
  resolver.setBinaryKind(NativeBinaryKind::PieOrShared);
  resolver.setPointerByteSize(8);
  resolver.addInternalFunction(0x2000, "FUN_2000");
  resolver.addInternalFunction(0x401000, "app_fn");
  resolver.addInternalFunction(0x402000, "runtime_fn", true);
  resolver.addExternalPltStub(0x405000, "ext_fn");
  resolver.addPcThunk(0x404000, "ecx");

  bool ok = true;

  // PIE + RawImmediate must never symbolize, even on an exact
  // internal-function hit (the mov $0x2000 / BUFSIZ case).
  ResolvedConstant raw = resolver.resolveConstant(
      0x2000, 8, ConstantAddressOrigin::RawImmediate);
  ok &= expectTrue(raw.RefKind == ResolvedConstant::Kind::ScalarInteger,
                   "PIE RawImmediate 0x2000 was symbolized");

  ResolvedConstant lea = resolver.resolveConstant(
      0x401000, 8, ConstantAddressOrigin::PcRelativeLea);
  ok &= expectTrue(lea.RefKind == ResolvedConstant::Kind::FunctionRef &&
                       !lea.IsExternal && lea.Name == "app_fn" &&
                       lea.Offset == 0,
                   "PIE PcRelativeLea internal function not resolved");

  ResolvedConstant glue = resolver.resolveConstant(
      0x402000, 8, ConstantAddressOrigin::PcRelativeLea);
  ok &= expectTrue(glue.RefKind == ResolvedConstant::Kind::ScalarInteger,
                   "PIE PcRelativeLea runtime glue was symbolized");

  ResolvedConstant plt = resolver.resolveConstant(
      0x405000, 8, ConstantAddressOrigin::PcRelativeLea);
  ok &= expectTrue(plt.RefKind == ResolvedConstant::Kind::FunctionRef &&
                       plt.IsExternal && plt.Name == "ext_fn",
                   "PIE PcRelativeLea PLT stub not resolved as external");

  ResolvedConstant thunk = resolver.resolveConstant(
      0x404000, 8, ConstantAddressOrigin::PcRelativeLea);
  ok &= expectTrue(thunk.RefKind == ResolvedConstant::Kind::ScalarInteger,
                   "PIE PcRelativeLea PC thunk was symbolized");

  ResolvedCallTarget thunkCall = resolver.resolveDirectCall(0x404000);
  ok &= expectTrue(thunkCall.TargetKind ==
                       ResolvedCallTarget::Kind::PcThunk &&
                   thunkCall.Name == "ecx",
                   "direct call to PC thunk not resolved");

  ResolvedCallTarget pltCall = resolver.resolveDirectCall(0x405000);
  ok &= expectTrue(pltCall.TargetKind ==
                       ResolvedCallTarget::Kind::ExternalFunction &&
                   pltCall.Name == "ext_fn",
                   "direct call to PLT stub not resolved");

  ResolvedCallTarget internalCall = resolver.resolveDirectCall(0x401000);
  ok &= expectTrue(internalCall.TargetKind ==
                       ResolvedCallTarget::Kind::InternalFunction &&
                   internalCall.Name == "app_fn",
                   "direct call to internal function not resolved");

  ResolvedCallTarget tailPlt = resolver.resolveTailBranch(0x405000);
  ok &= expectTrue(tailPlt.TargetKind ==
                       ResolvedCallTarget::Kind::ExternalFunction,
                   "tail branch to PLT stub not resolved");

  return ok;
}

bool testResolverExecRules() {
  NativeAddressResolver resolver;
  // Default binary kind is Executable for synthetic tests.
  resolver.addInternalFunction(0x401000, "app_fn");
  resolver.addInternalFunction(0x402000, "runtime_fn", true);
  resolver.addExternalPltStub(0x405000, "ext_fn");

  bool ok = true;
  ok &= expectTrue(resolver.binaryKind() == NativeBinaryKind::Executable,
                   "default binary kind is not Executable");

  ResolvedConstant raw = resolver.resolveConstant(
      0x401000, 8, ConstantAddressOrigin::RawImmediate);
  ok &= expectTrue(raw.RefKind == ResolvedConstant::Kind::FunctionRef &&
                       !raw.IsExternal && raw.Name == "app_fn",
                   "ET_EXEC RawImmediate internal function not resolved");

  ResolvedConstant glue = resolver.resolveConstant(
      0x402000, 8, ConstantAddressOrigin::RawImmediate);
  ok &= expectTrue(glue.RefKind == ResolvedConstant::Kind::ScalarInteger,
                   "ET_EXEC RawImmediate runtime glue was symbolized");

  ResolvedConstant plt = resolver.resolveConstant(
      0x405000, 8, ConstantAddressOrigin::RawImmediate);
  ok &= expectTrue(plt.RefKind == ResolvedConstant::Kind::FunctionRef &&
                       plt.IsExternal && plt.Name == "ext_fn",
                   "ET_EXEC RawImmediate PLT stub not resolved as external");

  return ok;
}

bool testResolverIndirectAndStaticMemory() {
  NativeAddressResolver emptyResolver;
  bool ok = true;
  ok &= expectTrue(emptyResolver.empty(), "fresh resolver is not empty");

  NativeAddressResolver resolver;
  resolver.addIndirectExternalFunctionSlot(0x500000, "ext_fn");
  resolver.addRelocatedInternalFunctionSlot(0x501000, "app_fn", true);
  resolver.addRelocatedInternalFunctionSlot(0x502000, "app_fn", false);
  resolver.addCopyExternalDataSlot(0x503000, "stdout");
  resolver.addGotExternalDataSlot(0x504000, "ext_data");

  ok &= expectTrue(!resolver.empty(), "populated resolver reports empty");

  ResolvedIndirectSlot external = resolver.resolveIndirectSlot(0x500000);
  ok &= expectTrue(external.SlotKind ==
                           ResolvedIndirectSlot::Kind::ExternalFunction &&
                       external.Name == "ext_fn",
                   "indirect external slot not resolved");

  ResolvedIndirectSlot relro = resolver.resolveIndirectSlot(0x501000);
  ok &= expectTrue(relro.SlotKind ==
                       ResolvedIndirectSlot::Kind::RelroInternalFunction &&
                   relro.Name == "app_fn",
                   "indirect RELRO internal slot not resolved");

  ResolvedIndirectSlot mutableSlot = resolver.resolveIndirectSlot(0x502000);
  ok &= expectTrue(mutableSlot.SlotKind ==
                       ResolvedIndirectSlot::Kind::MutableRelocatedSlot &&
                   mutableSlot.Name == "app_fn",
                   "indirect mutable relocated slot not resolved");

  ResolvedMemorySlot copyRead =
      resolver.resolveStaticMemory(0x503000, 8, false);
  ok &= expectTrue(copyRead.SlotKind ==
                       ResolvedMemorySlot::Kind::CopyExternalData &&
                   copyRead.Name == "stdout",
                   "static copy slot read not resolved");

  ResolvedMemorySlot copyWrite =
      resolver.resolveStaticMemory(0x503000, 8, true);
  ok &= expectTrue(copyWrite.SlotKind ==
                       ResolvedMemorySlot::Kind::CopyExternalData,
                   "static copy slot write not resolved");

  ResolvedMemorySlot gotData =
      resolver.resolveStaticMemory(0x504000, 8, false);
  ok &= expectTrue(gotData.SlotKind ==
                       ResolvedMemorySlot::Kind::GotExternalData &&
                   gotData.Name == "ext_data",
                   "static GOT external data read not resolved");

  ResolvedMemorySlot gotFn =
      resolver.resolveStaticMemory(0x500000, 8, false);
  ok &= expectTrue(gotFn.SlotKind ==
                       ResolvedMemorySlot::Kind::GotExternalFunction &&
                   gotFn.Name == "ext_fn",
                   "static GOT external function not resolved");

  ResolvedMemorySlot relroSlot =
      resolver.resolveStaticMemory(0x501000, 8, false);
  ok &= expectTrue(relroSlot.SlotKind ==
                       ResolvedMemorySlot::Kind::RelroPointerSlot &&
                   relroSlot.IsRelroImmutable,
                   "static RELRO pointer slot not resolved");

  ResolvedConstant copyConst = resolver.resolveConstant(
      0x503000, 8, ConstantAddressOrigin::PcRelativeLea);
  ok &= expectTrue(copyConst.RefKind ==
                           ResolvedConstant::Kind::GlobalDataRef &&
                       copyConst.IsExternal &&
                   copyConst.Name == "stdout",
                   "copy slot constant not resolved as global data");

  return ok;
}

std::string fixturePath(const char *argv0, const std::string &relative) {
  std::error_code ec;
  std::filesystem::path direct(relative);
  if (std::filesystem::exists(direct, ec)) {
    return direct.string();
  }
  std::filesystem::path parentRelative =
      std::filesystem::path("..") / relative;
  if (std::filesystem::exists(parentRelative, ec)) {
    return parentRelative.string();
  }
  if (argv0 != nullptr) {
    std::filesystem::path exePath(argv0);
    // argv0 like ./build/bin/native_linker_test -> repo root is ../..
    std::filesystem::path fromExe =
        exePath.parent_path().parent_path() / relative;
    if (std::filesystem::exists(fromExe, ec)) {
      return fromExe.string();
    }
  }
  return relative;
}

bool fixtureExists(const std::string &path) {
  std::error_code ec;
  return std::filesystem::exists(std::filesystem::path(path), ec);
}

std::unique_ptr<LIEF::ELF::Binary> parseFixture(const std::string &path) {
  try {
    return LIEF::ELF::Parser::parse(path);
  } catch (const std::exception &error) {
    std::cerr << "failed to parse fixture " << path << ": " << error.what()
              << '\n';
    return nullptr;
  }
}

bool testLinkedImageX86_64(const char *argv0) {
  std::string path = fixturePath(
      argv0, "tests/fixtures/native/downloads/fortune-x86_64/usr/games/fortune");
  if (!fixtureExists(path)) {
    std::cerr << "skipping x86_64 fortune fixture (not found)\n";
    return true;
  }
  auto binary = parseFixture(path);
  if (!binary) {
    return false;
  }
  NativeLinkedImage image = NativeLinkedImage::build(*binary);

  bool ok = true;
  ok &= expectTrue(image.binaryKind() == NativeBinaryKind::PieOrShared,
                   "x86_64 fortune is not PieOrShared");
  ok &= expectTrue(!image.relroRanges().empty(),
                   "x86_64 fortune has no RELRO ranges");
  ok &= expectTrue(!image.pltEntries().empty(),
                   "x86_64 fortune has no PLT entries");
  ok &= expectTrue(!image.relocations().empty(),
                   "x86_64 fortune has no relocations");

  bool hasInterestingRelocation = false;
  for (const NativeRelocatedSlot &slot : image.relocations()) {
    if (slot.Kind == NativeRelocationKind::Copy ||
        slot.Kind == NativeRelocationKind::JumpSlot ||
        slot.Kind == NativeRelocationKind::Relative) {
      hasInterestingRelocation = true;
      break;
    }
  }
  ok &= expectTrue(hasInterestingRelocation,
                   "x86_64 fortune has no Copy/JumpSlot/Relative relocation");

  // .init lives at 0x2000 in this fixture and is runtime glue.
  ok &= expectTrue(image.isRuntimeGlueAddress(0x2000),
                   "x86_64 fortune 0x2000 (.init) is not runtime glue");

  ok &= expectTrue(image.findSection(".init") != nullptr,
                   "x86_64 fortune .init section not found");
  ok &= expectTrue(image.plt0GotSlot().has_value(),
                   "x86_64 fortune plt0 GOT slot not recorded");
  ok &= expectTrue(image.startupHooks().EntryPoint != 0,
                   "x86_64 fortune entry point not recorded");
  ok &= expectTrue(!image.hasTextRelocations(),
                   "x86_64 fortune unexpectedly has text relocations");
  ok &= expectTrue(!image.relocatedPointers().empty(),
                   "x86_64 fortune has no relocated pointers");
  ok &= expectTrue(!image.relroRanges().empty() &&
                       image.isRelroAddress(image.relroRanges().front().Start),
                   "x86_64 fortune RELRO range does not contain its start");
  const NativeLinkedEntity *fgets = image.entityByName("fgets");
  ok &= expectTrue(fgets != nullptr &&
                       fgets->Kind == NativeEntityKind::ExternalFunction,
                   "x86_64 fortune fgets entity not an external function");
  return ok;
}

bool testLinkedImageI386(const char *argv0) {
  std::string path = fixturePath(
      argv0, "tests/fixtures/native/downloads/fortune-i386/usr/games/fortune");
  if (!fixtureExists(path)) {
    std::cerr << "skipping i386 fortune fixture (not found)\n";
    return true;
  }
  auto binary = parseFixture(path);
  if (!binary) {
    return false;
  }
  NativeLinkedImage image = NativeLinkedImage::build(*binary);

  bool ok = true;
  ok &= expectTrue(image.binaryKind() == NativeBinaryKind::PieOrShared,
                   "i386 fortune is not PieOrShared");
  ok &= expectTrue(image.pointerSize() == 4,
                   "i386 fortune pointer size is not 4");
  ok &= expectTrue(!image.pltEntries().empty(),
                   "i386 fortune has no PLT entries");
  ok &= expectTrue(!image.relocations().empty(),
                   "i386 fortune has no relocations");
  ok &= expectTrue(!image.relocatedPointers().empty(),
                   "i386 fortune RELATIVE implicit addends not applied");
  if (!image.pltEntries().empty()) {
    ok &= expectTrue(image.pltEntryAtStub(image.pltEntries().front().StubAddress) !=
                         nullptr,
                     "i386 fortune PLT stub round-trip lookup failed");
    ok &= expectTrue(image.pltEntryAtGot(image.pltEntries().front().GotAddress) !=
                         nullptr,
                     "i386 fortune PLT GOT round-trip lookup failed");
  }
  return ok;
}

// Minimal synthetic ELF64 (x86-64, ET_DYN, VA == file offset) carrying a
// .plt.got section whose stubs jump through GLOB_DAT slots in .got, so
// NativeLinkedImage's .plt.got parsing can be exercised without an
// on-disk binary fixture. Each stub is either the 16-byte CET form
// (endbr64; jmp *disp(%rip)) or the 8-byte non-CET form
// (jmp *disp(%rip); nop), mirroring real clang/gcc output.
struct SyntheticPltGotStubSpec {
  const char *SymbolName;
  bool Cet;
};

struct SyntheticPltGotElf {
  std::vector<uint8_t> Bytes;
  uint64_t PltGotSize = 0;
  std::vector<uint64_t> StubAddresses;
  std::vector<uint64_t> GotAddresses;
};

void putU16(std::vector<uint8_t> &bytes, size_t offset, uint16_t value) {
  for (size_t i = 0; i < sizeof(value); ++i) {
    bytes[offset + i] = static_cast<uint8_t>((value >> (i * 8)) & 0xff);
  }
}

void putU32(std::vector<uint8_t> &bytes, size_t offset, uint32_t value) {
  for (size_t i = 0; i < sizeof(value); ++i) {
    bytes[offset + i] = static_cast<uint8_t>((value >> (i * 8)) & 0xff);
  }
}

void putU64(std::vector<uint8_t> &bytes, size_t offset, uint64_t value) {
  for (size_t i = 0; i < sizeof(value); ++i) {
    bytes[offset + i] = static_cast<uint8_t>((value >> (i * 8)) & 0xff);
  }
}

uint64_t alignUp8(uint64_t value, uint64_t alignment) {
  return (value + alignment - 1) / alignment * alignment;
}

SyntheticPltGotElf
buildSyntheticPltGotElf(const std::vector<SyntheticPltGotStubSpec> &stubs) {
  SyntheticPltGotElf result;
  for (const SyntheticPltGotStubSpec &stub : stubs) {
    result.PltGotSize += stub.Cet ? 16 : 8;
  }

  // .dynstr: "\0" + one FUNC name per stub.
  std::vector<uint8_t> dynstr = {0};
  std::vector<uint32_t> nameOffsets;
  for (const SyntheticPltGotStubSpec &stub : stubs) {
    nameOffsets.push_back(static_cast<uint32_t>(dynstr.size()));
    const char *name = stub.SymbolName;
    dynstr.insert(dynstr.end(), name, name + std::strlen(name) + 1);
  }

  // .shstrtab.
  std::vector<uint8_t> shstr = {0};
  auto addShName = [&shstr](const char *name) {
    uint32_t offset = static_cast<uint32_t>(shstr.size());
    shstr.insert(shstr.end(), name, name + std::strlen(name) + 1);
    return offset;
  };
  const uint32_t shNameDynsym = addShName(".dynsym");
  const uint32_t shNameDynstr = addShName(".dynstr");
  const uint32_t shNameRelaDyn = addShName(".rela.dyn");
  const uint32_t shNamePltGot = addShName(".plt.got");
  const uint32_t shNameGot = addShName(".got");
  const uint32_t shNameDynamic = addShName(".dynamic");
  const uint32_t shNameShstrtab = addShName(".shstrtab");

  // Section layout (VA == file offset for every section).
  uint64_t cursor = 64 + 2 * 56; // ELF header + 2 program headers
  auto nextOffset = [&cursor](uint64_t size, uint64_t alignment) {
    cursor = alignUp8(cursor, alignment);
    uint64_t offset = cursor;
    cursor += size;
    return offset;
  };
  const uint64_t dynstrOff = nextOffset(dynstr.size(), 1);
  const uint64_t dynsymOff = nextOffset((stubs.size() + 1) * 24, 8);
  const uint64_t relaOff = nextOffset(stubs.size() * 24, 8);
  const uint64_t pltGotOff = nextOffset(result.PltGotSize, 8);
  const uint64_t gotOff = nextOffset(stubs.size() * 8, 8);
  const uint64_t dynamicOff = nextOffset(8 * 16, 8);
  const uint64_t shstrOff = nextOffset(shstr.size(), 1);
  const uint64_t shoff = alignUp8(cursor, 8);
  const uint64_t totalSize = shoff + 8 * 64;

  uint64_t stubOff = pltGotOff;
  for (size_t i = 0; i < stubs.size(); ++i) {
    result.StubAddresses.push_back(stubOff);
    result.GotAddresses.push_back(gotOff + i * 8);
    stubOff += stubs[i].Cet ? 16 : 8;
  }

  std::vector<uint8_t> &bytes = result.Bytes;
  bytes.assign(static_cast<size_t>(totalSize), 0);
  auto copyAt = [&bytes](uint64_t offset, const std::vector<uint8_t> &data) {
    std::memcpy(bytes.data() + static_cast<size_t>(offset), data.data(),
                data.size());
  };
  copyAt(dynstrOff, dynstr);
  copyAt(shstrOff, shstr);

  // .plt.got stubs.
  for (size_t i = 0; i < stubs.size(); ++i) {
    const size_t stub = static_cast<size_t>(result.StubAddresses[i]);
    const int64_t disp = static_cast<int64_t>(result.GotAddresses[i]) -
                         static_cast<int64_t>(stub + (stubs[i].Cet ? 10 : 6));
    if (stubs[i].Cet) {
      const uint8_t prefix[] = {0xf3, 0x0f, 0x1e, 0xfa, 0xff, 0x25};
      const uint8_t padding[] = {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00};
      std::memcpy(bytes.data() + stub, prefix, sizeof(prefix));
      putU32(bytes, stub + 6, static_cast<uint32_t>(disp));
      std::memcpy(bytes.data() + stub + 10, padding, sizeof(padding));
    } else {
      const uint8_t prefix[] = {0xff, 0x25};
      const uint8_t padding[] = {0x66, 0x90};
      std::memcpy(bytes.data() + stub, prefix, sizeof(prefix));
      putU32(bytes, stub + 2, static_cast<uint32_t>(disp));
      std::memcpy(bytes.data() + stub + 6, padding, sizeof(padding));
    }
  }

  // .dynsym: entry 0 is null; entries 1..n are undefined GLOBAL FUNC.
  for (size_t i = 0; i < stubs.size(); ++i) {
    const size_t base = static_cast<size_t>(dynsymOff + (i + 1) * 24);
    putU32(bytes, base, nameOffsets[i]);
    bytes[base + 4] = 0x12; // STB_GLOBAL(1) << 4 | STT_FUNC(2)
  }

  // .rela.dyn: R_X86_64_GLOB_DAT (6) against symbol i+1 at .got[i].
  for (size_t i = 0; i < stubs.size(); ++i) {
    const size_t base = static_cast<size_t>(relaOff + i * 24);
    putU64(bytes, base, result.GotAddresses[i]);
    putU64(bytes, base + 8, ((static_cast<uint64_t>(i + 1) << 32) | 6));
    putU64(bytes, base + 16, 0);
  }

  // .dynamic entries.
  const std::pair<int64_t, uint64_t> dynamicEntries[] = {
      {5, dynstrOff},                          // DT_STRTAB
      {6, dynsymOff},                          // DT_SYMTAB
      {10, dynstr.size()},                     // DT_STRSZ
      {11, 24},                                // DT_SYMENT
      {7, relaOff},                            // DT_RELA
      {8, static_cast<uint64_t>(stubs.size() * 24)}, // DT_RELASZ
      {9, 24},                                 // DT_RELAENT
      {0, 0},                                  // DT_NULL
  };
  for (size_t i = 0; i < sizeof(dynamicEntries) / sizeof(dynamicEntries[0]);
       ++i) {
    const size_t base = static_cast<size_t>(dynamicOff + i * 16);
    putU64(bytes, base, static_cast<uint64_t>(dynamicEntries[i].first));
    putU64(bytes, base + 8, dynamicEntries[i].second);
  }

  // ELF header.
  bytes[0] = 0x7f;
  bytes[1] = 'E';
  bytes[2] = 'L';
  bytes[3] = 'F';
  bytes[4] = 2; // ELFCLASS64
  bytes[5] = 1; // ELFDATA2LSB
  bytes[6] = 1; // EV_CURRENT
  putU16(bytes, 16, 3); // ET_DYN
  putU16(bytes, 18, 62); // EM_X86_64
  putU32(bytes, 20, 1); // EV_CURRENT
  putU64(bytes, 24, 0); // e_entry
  putU64(bytes, 32, 64); // e_phoff
  putU64(bytes, 40, shoff); // e_shoff
  putU32(bytes, 48, 0); // e_flags
  putU16(bytes, 52, 64); // e_ehsize
  putU16(bytes, 54, 56); // e_phentsize
  putU16(bytes, 56, 2); // e_phnum
  putU16(bytes, 58, 64); // e_shentsize
  putU16(bytes, 60, 8); // e_shnum
  putU16(bytes, 62, 7); // e_shstrndx

  // Program headers: one PT_LOAD (R+X) over the whole file and PT_DYNAMIC.
  putU32(bytes, 64, 1); // PT_LOAD
  putU32(bytes, 68, 5); // PF_R | PF_X
  putU64(bytes, 72, 0); // p_offset
  putU64(bytes, 80, 0); // p_vaddr
  putU64(bytes, 88, 0); // p_paddr
  putU64(bytes, 96, totalSize); // p_filesz
  putU64(bytes, 104, totalSize); // p_memsz
  putU64(bytes, 112, 0x1000); // p_align
  putU32(bytes, 120, 2); // PT_DYNAMIC
  putU32(bytes, 124, 6); // PF_R | PF_W
  putU64(bytes, 128, dynamicOff); // p_offset
  putU64(bytes, 136, dynamicOff); // p_vaddr
  putU64(bytes, 144, dynamicOff); // p_paddr
  putU64(bytes, 152, 8 * 16); // p_filesz
  putU64(bytes, 160, 8 * 16); // p_memsz
  putU64(bytes, 168, 8); // p_align

  // Section headers.
  auto putShdr = [&bytes, shoff](size_t index, uint32_t name, uint32_t type,
                                 uint64_t flags, uint64_t addr, uint64_t size,
                                 uint32_t link, uint32_t info, uint64_t align,
                                 uint64_t entsize) {
    const size_t base = static_cast<size_t>(shoff + index * 64);
    putU32(bytes, base, name);
    putU32(bytes, base + 4, type);
    putU64(bytes, base + 8, flags);
    putU64(bytes, base + 16, addr);
    putU64(bytes, base + 24, addr); // sh_offset == VA in this synthetic file
    putU64(bytes, base + 32, size);
    putU32(bytes, base + 40, link);
    putU32(bytes, base + 44, info);
    putU64(bytes, base + 48, align);
    putU64(bytes, base + 56, entsize);
  };
  bool allCet = !stubs.empty();
  for (const SyntheticPltGotStubSpec &stub : stubs) {
    allCet &= stub.Cet;
  }
  putShdr(1, shNameDynsym, 11, 0x2, dynsymOff, (stubs.size() + 1) * 24, 2, 1,
          8, 24); // SHT_DYNSYM, SHF_ALLOC
  putShdr(2, shNameDynstr, 3, 0x2, dynstrOff, dynstr.size(), 0, 0, 1, 0);
  putShdr(3, shNameRelaDyn, 4, 0x2, relaOff, stubs.size() * 24, 1, 0, 8,
          24); // SHT_RELA, SHF_ALLOC
  putShdr(4, shNamePltGot, 1, 0x2 | 0x4, pltGotOff, result.PltGotSize, 0, 0, 8,
          allCet ? 16 : 8); // SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR
  putShdr(5, shNameGot, 1, 0x2 | 0x1, gotOff, stubs.size() * 8, 0, 0, 8,
          8); // SHT_PROGBITS, SHF_ALLOC | SHF_WRITE
  putShdr(6, shNameDynamic, 6, 0x2 | 0x1, dynamicOff, 8 * 16, 2, 0, 8,
          16); // SHT_DYNAMIC
  putShdr(7, shNameShstrtab, 3, 0, 0, shstr.size(), 0, 0, 1, 0);
  // putShdr wrote sh_offset = addr; .shstrtab has addr 0, fix its offset.
  putU64(bytes, static_cast<size_t>(shoff + 7 * 64 + 24), shstrOff);

  return result;
}

bool expectPltGotElf(const char *tag,
                     const std::vector<SyntheticPltGotStubSpec> &stubs) {
  SyntheticPltGotElf elf = buildSyntheticPltGotElf(stubs);
  std::string fileName = std::string("notdec-native-linker-test-") + tag +
                         "-pltgot.elf";
  std::error_code ec;
  std::filesystem::path path =
      std::filesystem::temp_directory_path(ec) / fileName;
  if (ec) {
    std::cerr << "cannot locate temp directory for " << tag << '\n';
    return false;
  }
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
      std::cerr << "cannot write synthetic ELF for " << tag << '\n';
      return false;
    }
    out.write(reinterpret_cast<const char *>(elf.Bytes.data()),
              static_cast<std::streamsize>(elf.Bytes.size()));
    if (!out) {
      std::cerr << "failed writing synthetic ELF for " << tag << '\n';
      return false;
    }
  }
  auto binary = parseFixture(path.string());
  std::filesystem::remove(path, ec);
  if (!binary) {
    return false;
  }
  NativeLinkedImage image = NativeLinkedImage::build(*binary);

  bool ok = true;
  auto labelled = [tag](const char *what) {
    return std::string(tag) + ": " + what;
  };
  const NativeLinkedSection *pltGot = image.findSection(".plt.got");
  ok &= expectTrue(pltGot != nullptr,
                   labelled(".plt.got section not found").c_str());
  if (pltGot != nullptr) {
    ok &= expectTrue(pltGot->Size == elf.PltGotSize,
                     labelled(".plt.got size mismatch").c_str());
  }
  ok &= expectTrue(image.pltEntries().size() == stubs.size(),
                   labelled("unexpected .plt.got PLT entry count").c_str());
  for (size_t i = 0; i < stubs.size(); ++i) {
    const NativeLinkedPltEntry *byStub =
        image.pltEntryAtStub(elf.StubAddresses[i]);
    ok &= expectTrue(byStub != nullptr,
                     labelled("no PLT entry at stub address").c_str());
    if (byStub != nullptr) {
      ok &= expectTrue(byStub->SymbolName == stubs[i].SymbolName,
                       labelled("PLT entry symbol mismatch").c_str());
      ok &= expectTrue(byStub->GotAddress == elf.GotAddresses[i],
                       labelled("PLT entry GOT address mismatch").c_str());
    }
    const NativeLinkedPltEntry *byGot =
        image.pltEntryAtGot(elf.GotAddresses[i]);
    ok &= expectTrue(byGot != nullptr &&
                         byGot->SymbolName == stubs[i].SymbolName,
                     labelled("no matching PLT entry at GOT address").c_str());
  }
  return ok;
}

bool testLinkedImagePltGotStubForms() {
  bool ok = true;
  // Odd count of 8-byte non-CET stubs: 24-byte .plt.got (the O2/dir
  // shapes, where the middle stub is malloc@plt). The old parser bailed
  // out on Size % 16 != 0 and matched no symbol at all.
  ok &= expectPltGotElf("noncet3",
                        {{"free", false}, {"malloc", false}, {"__cxa_finalize", false}});
  // 16-byte CET regression: two CET stubs must still resolve, with the
  // 16-byte stride advancing past the first stub.
  ok &= expectPltGotElf("cet2", {{"malloc", true}, {"free", true}});
  // Mixed section: CET stub followed by non-CET stubs.
  ok &= expectPltGotElf("mixed",
                        {{"malloc", true}, {"free", false}, {"realloc", false}});
  return ok;
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 1) {
    return EXIT_FAILURE;
  }
  bool ok = true;
  ok &= testResolverPieRules();
  ok &= testResolverExecRules();
  ok &= testResolverIndirectAndStaticMemory();
  ok &= testLinkedImageX86_64(argv[0]);
  ok &= testLinkedImageI386(argv[0]);
  ok &= testLinkedImagePltGotStubForms();
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
