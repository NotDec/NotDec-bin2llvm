cmake_minimum_required(VERSION 3.14)
project(notdec-bin2llvm
  LANGUAGES CXX
  VERSION 0.0.1
)

include(CTest)

if (BUILD_TESTING)
  add_test(
    NAME notdec.bench2_native_discovery_debug_oracle_unit
    COMMAND
      python3
      "${PROJECT_SOURCE_DIR}/tests/bench2_native_discovery_debug_check_test.py"
  )

  add_test(
    NAME notdec.native_register_residue_audit.unit
    COMMAND
      python3
      "${PROJECT_SOURCE_DIR}/tests/native_register_residue_audit_test.py"
  )

  add_test(
    NAME notdec.sem_equiv_canonicalize.unit
    COMMAND
      python3
      "${PROJECT_SOURCE_DIR}/tests/sem_equiv_canonicalize_test.py"
  )
endif ()

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

include(FindLLVM)

option(NOTDEC_BIN2LLVM_ENABLE_SLEIGH "Enable sleigh dependency for future lifting work." OFF)
set(
  NOTDEC_BIN2LLVM_SLEIGH_GIT_REPOSITORY
  "https://github.com/lifting-bits/sleigh.git"
  CACHE STRING
  "Git repository used when fetching sleigh."
)
set(
  NOTDEC_BIN2LLVM_SLEIGH_GIT_TAG
  "c1aec71e4090a57daea1544379c63537e5e1add7"
  CACHE STRING
  "Pinned sleigh commit used by FetchContent."
)
set(
  NOTDEC_BIN2LLVM_SLEIGH_SOURCE_DIR
  ""
  CACHE PATH
  "Optional local sleigh source override. When set, FetchContent uses this source tree."
)
set(
  NOTDEC_BIN2LLVM_GHIDRA_SOURCE_DIR
  "/sn640/ghidra"
  CACHE PATH
  "Ghidra source checkout used by lifting-bits/sleigh. Keep it at the Ghidra tag pinned by sleigh."
)

option(NOTDEC_BIN2LLVM_ENABLE_LIEF "Enable LIEF dependency for native binary parsing work." OFF)
set(
  NOTDEC_BIN2LLVM_LIEF_GIT_REPOSITORY
  "https://github.com/lief-project/LIEF.git"
  CACHE STRING
  "Git repository used when fetching LIEF."
)
set(
  NOTDEC_BIN2LLVM_LIEF_GIT_TAG
  "0.17.6"
  CACHE STRING
  "Pinned LIEF release tag used by FetchContent."
)
set(
  NOTDEC_BIN2LLVM_LIEF_SOURCE_DIR
  ""
  CACHE PATH
  "Optional local LIEF source override. When set, FetchContent uses this source tree."
)

if (NOTDEC_BIN2LLVM_ENABLE_SLEIGH)
  include(FetchContent)

  # Keep the first integration narrow: libraries plus ToB support helpers.
  set(sleigh_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
  set(sleigh_BUILD_SLEIGHSPECS OFF CACHE BOOL "" FORCE)
  set(sleigh_BUILD_SUPPORT ON CACHE BOOL "" FORCE)
  set(sleigh_BUILD_EXTRATOOLS OFF CACHE BOOL "" FORCE)

  if (NOTDEC_BIN2LLVM_SLEIGH_SOURCE_DIR)
    set(FETCHCONTENT_SOURCE_DIR_SLEIGH "${NOTDEC_BIN2LLVM_SLEIGH_SOURCE_DIR}")
  endif ()
  if (NOTDEC_BIN2LLVM_GHIDRA_SOURCE_DIR)
    set(FETCHCONTENT_SOURCE_DIR_GHIDRASOURCE
        "${NOTDEC_BIN2LLVM_GHIDRA_SOURCE_DIR}")
  endif ()

  FetchContent_Declare(
    sleigh
    GIT_REPOSITORY "${NOTDEC_BIN2LLVM_SLEIGH_GIT_REPOSITORY}"
    GIT_TAG "${NOTDEC_BIN2LLVM_SLEIGH_GIT_TAG}"
  )
  FetchContent_MakeAvailable(sleigh)

  # FindLLVM.cmake sets -fno-rtti globally to match LLVM. Sleigh itself uses
  # dynamic_cast internally, so its own targets need RTTI turned back on.
  if (TARGET sleigh_sla)
    target_compile_options(sleigh_sla PRIVATE -frtti)
  endif ()
  if (TARGET sleigh_decomp)
    target_compile_options(sleigh_decomp PRIVATE -frtti)
  endif ()
  if (TARGET sleigh_support)
    target_compile_options(sleigh_support PRIVATE -frtti)
  endif ()
endif ()

if (NOTDEC_BIN2LLVM_ENABLE_LIEF)
  include(FetchContent)

  # Start with the upstream release layout and keep the integration small.
  set(LIEF_TESTS OFF CACHE BOOL "" FORCE)
  set(LIEF_PYTHON_API OFF CACHE BOOL "" FORCE)
  set(LIEF_EXAMPLES OFF CACHE BOOL "" FORCE)

  if (NOTDEC_BIN2LLVM_LIEF_SOURCE_DIR)
    set(FETCHCONTENT_SOURCE_DIR_LIEF "${NOTDEC_BIN2LLVM_LIEF_SOURCE_DIR}")
  endif ()

  FetchContent_Declare(
    lief
    GIT_REPOSITORY "${NOTDEC_BIN2LLVM_LIEF_GIT_REPOSITORY}"
    GIT_TAG "${NOTDEC_BIN2LLVM_LIEF_GIT_TAG}"
  )
  FetchContent_MakeAvailable(lief)
endif ()

option(NOTDEC_BIN2LLVM_ENABLE_GTIRB "Enable GTIRB frontend facts for native discovery." ON)
if (NOTDEC_BIN2LLVM_ENABLE_GTIRB)
  find_package(gtirb QUIET)
  find_package(Boost QUIET COMPONENTS filesystem program_options system)
  find_package(gtirb_pprinter QUIET)
  if (NOT gtirb_FOUND)
    message(WARNING "GTIRB package not found; native gtirb decode mode will be unavailable.")
  elseif (NOT gtirb_pprinter_FOUND)
    message(WARNING "gtirb-pprinter package not found; native gtirb decode mode may not read ddisasm auxdata.")
  endif ()
endif ()

include_directories("${PROJECT_SOURCE_DIR}/include")
include_directories("${PROJECT_SOURCE_DIR}/include/notdec-bin2llvm")

add_subdirectory(lib)
add_subdirectory(tools)

if (BUILD_TESTING)
  add_executable(native_abi_cspec_test
    tests/native_abi_cspec_test.cpp
  )

  target_link_libraries(native_abi_cspec_test
    PRIVATE
      notdec-bin2llvm-core
  )

  add_test(
    NAME notdec.native_abi.cspec
    COMMAND
      native_abi_cspec_test
      "${NOTDEC_BIN2LLVM_GHIDRA_SOURCE_DIR}/Ghidra/Processors/x86/data/languages/x86-64-gcc.cspec"
  )

  add_executable(native_pipeline_config_test
    tests/native_pipeline_config_test.cpp
  )

  target_link_libraries(native_pipeline_config_test
    PRIVATE
      notdec-bin2llvm-core
  )

  add_test(
    NAME notdec.native_pipeline_config
    COMMAND
      native_pipeline_config_test
  )

  add_executable(native_ir_override_test
    tests/native_ir_override_test.cpp
  )

  target_link_libraries(native_ir_override_test
    PRIVATE
      notdec-bin2llvm-core
  )

  add_test(
    NAME notdec.native_ir_override
    COMMAND
      native_ir_override_test
  )

  add_executable(native_register_read_provenance_test
    tests/native_register_read_provenance_test.cpp
  )

  target_link_libraries(native_register_read_provenance_test
    PRIVATE
      notdec-bin2llvm-core
  )

  add_test(
    NAME notdec.native_register_read_provenance
    COMMAND
      native_register_read_provenance_test
  )

  add_executable(native_interface_materialize_test
    tests/native_interface_materialize_test.cpp
  )

  target_link_libraries(native_interface_materialize_test
    PRIVATE
      notdec-bin2llvm-core
  )

  add_test(
    NAME notdec.native_interface_materialize
    COMMAND
      native_interface_materialize_test
  )

  add_executable(native_rodata_materialize_test
    tests/native_rodata_materialize_test.cpp
  )

  target_link_libraries(native_rodata_materialize_test
    PRIVATE
      notdec-bin2llvm-core
  )

  add_test(
    NAME notdec.native_rodata_materialize
    COMMAND
      native_rodata_materialize_test
  )

  add_executable(native_jumptable_switch_test
    tests/native_jumptable_switch_test.cpp
  )

  target_link_libraries(native_jumptable_switch_test
    PRIVATE
      notdec-bin2llvm-core
  )

  add_test(
    NAME notdec.native_jumptable_switch
    COMMAND
      native_jumptable_switch_test
  )

  add_executable(native_interface_closure_test
    tests/native_interface_closure_test.cpp
  )

  target_link_libraries(native_interface_closure_test
    PRIVATE
      notdec-bin2llvm-core
  )

  add_test(
    NAME notdec.native_interface_closure
    COMMAND
      native_interface_closure_test
  )

  add_executable(native_spill_reload_forward_test
    tests/native_spill_reload_forward_test.cpp
  )

  target_link_libraries(native_spill_reload_forward_test
    PRIVATE
      notdec-bin2llvm-core
  )

  add_test(
    NAME notdec.native_spill_reload_forward
    COMMAND
      native_spill_reload_forward_test
  )

  add_executable(native_stack_pad_slot_test
    tests/native_stack_pad_slot_test.cpp
  )

  target_link_libraries(native_stack_pad_slot_test
    PRIVATE
      notdec-bin2llvm-core
  )

  add_test(
    NAME notdec.native_stack_pad_slot
    COMMAND
      native_stack_pad_slot_test
  )

  add_executable(native_register_summary_test
    tests/native_register_summary_test.cpp
  )

  target_link_libraries(native_register_summary_test
    PRIVATE
      notdec-bin2llvm-core
  )

  add_test(
    NAME notdec.native_register_summary.fixpoint
    COMMAND
      native_register_summary_test
  )

  foreach(register_test_group core vararg stack peephole audit boundary localssa demand interface)
    add_executable(native_register_${register_test_group}_test
      tests/native_register_${register_test_group}_test.cpp
    )

    target_link_libraries(native_register_${register_test_group}_test
      PRIVATE
        notdec-bin2llvm-core
    )

    add_test(
      NAME notdec.register_elimination.${register_test_group}
      COMMAND
        native_register_${register_test_group}_test
    )
  endforeach()

  add_executable(pcode_to_llvm_test
    tests/pcode_to_llvm_test.cpp
  )

  target_link_libraries(pcode_to_llvm_test
    PRIVATE
      notdec-bin2llvm-core
  )

  add_test(
    NAME notdec.pcode_to_llvm.cfg
    COMMAND
      pcode_to_llvm_test
  )

  if (TARGET notdec-bin2llvm-native)
    add_executable(native_analysis_facts_test
      tests/native_analysis_facts_test.cpp
    )

    target_link_libraries(native_analysis_facts_test
      PRIVATE
        notdec-bin2llvm-native
    )

    add_test(
      NAME notdec.native_analysis.facts
      COMMAND
        native_analysis_facts_test
    )

    add_executable(native_linker_test
      tests/native_linker_test.cpp
    )

    target_link_libraries(native_linker_test
      PRIVATE
        notdec-bin2llvm-native
    )

    add_test(
      NAME notdec.native_linker
      COMMAND
        native_linker_test
    )

    add_executable(native_pe_test
      tests/native_pe_test.cpp
    )

    target_link_libraries(native_pe_test
      PRIVATE
        notdec-bin2llvm-native
    )

    add_test(
      NAME notdec.native_pe
      COMMAND
        native_pe_test
    )
  endif ()

endif ()
