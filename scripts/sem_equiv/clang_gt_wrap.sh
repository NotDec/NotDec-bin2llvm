#!/usr/bin/env bash
# clang_gt_wrap.sh -- two-step non-LTO Clang 22 wrapper producing GT bitcode.
#
# Design:
#   A plain `clang -c foo.c -o foo.o` runs the full middle-end optimizer
#   (including inlining) inside a single cc1 invocation, so there is no
#   artifact representing "the IR just before backend CodeGen".  To get a
#   ground-truth (GT) IR that is guaranteed not to be re-optimized or
#   re-inlined afterwards, a `.c -> .o` compile is split into:
#     step 1: clang <orig args, incl. -c/-O/-g and dep flags> -emit-llvm -o foo.gt.bc
#             (middle-end optimization happens here, exactly once)
#     step 2: clang -O<lvl> -Xclang -disable-llvm-optzns -c foo.gt.bc -o foo.o
#             (backend CodeGen only; -disable-llvm-optzns prevents the
#              middle-end pipeline and inlining from running a second time.
#              Codegen-relevant flags -- target/-march/-mcpu, -fPIE/-fPIC,
#              -g*, -fstack-protector*, -mllvm/-Xclang pairs, --sysroot, ...
#              -- are carried over from the original invocation.)
#   Every other invocation (link, -E preprocessing, configure probes that do
#   not look like a single .c -> .o compile, assembly inputs, -o /dev/null,
#   dependency-only modes) is passed through untouched to the real clang.
#
# Dependency files (-MD/-MMD/-MP/-MF/-MT/-MQ): keeping -c in step 1 makes
#   clang accept them together with -emit-llvm (verified experimentally:
#   without -c, -emit-llvm is rejected as a link action).  Step 1 therefore
#   keeps the dep flags verbatim so foo.d is generated exactly as with a
#   plain compile, with -MT still naming the .o.  Step 2 drops them (a .bc
#   has no headers to depend on).  If step 1 nevertheless fails, we retry
#   once without dep flags and regenerate the .d with a separate -E pass;
#   if that also fails we fall back to a plain single-step compile so the
#   build never breaks because of the wrapper (missing .gt.bc files are
#   then caught by the manifest checks).
#
# Set GT_WRAP_VERBOSE=1 to log the two-step decisions to stderr.

set -u

REAL_CLANG="${NOTDEC_REAL_CLANG:-/sn640/NotDec/llvm-22.1.0.obj/bin/clang}"

log() {
    if [ "${GT_WRAP_VERBOSE:-0}" = "1" ]; then
        printf 'clang-gt-wrap: %s\n' "$*" >&2
    fi
}

# ---------------------------------------------------------------------------
# Argument scan: is this a single-source `.c -> .o` compile?
# We track flags that consume the following argument as a value so that a
# value that merely ends in ".c" (e.g. -MF foo.c) is not mistaken for input.
# ---------------------------------------------------------------------------
has_c=0
has_special=0          # -E/-S/-M/-MM (exact) -- dep/preprocess/assembly-only modes
c_count=0
out=""
opt_flag="-O0"
declare -a args=("$@")

expect_value_for=""
i=0
while [ $i -lt ${#args[@]} ]; do
    a="${args[$i]}"
    if [ -n "$expect_value_for" ]; then
        expect_value_for=""
        i=$((i + 1))
        continue
    fi
    case "$a" in
        -o)
            if [ $((i + 1)) -lt ${#args[@]} ]; then out="${args[$((i + 1))]}"; fi
            expect_value_for="-o"
            ;;
        -o?*)
            out="${a#-o}"
            ;;
        -MF | -MT | -MQ | -MJ | -Xclang | -Xlinker | -Xassembler | -mllvm | \
        -target | --target | -arch | -isysroot | --sysroot | -B | -x | \
        -I | -isystem | -iquote | -idirafter | -include | -imacros | -D | -U | -L | -l | -std)
            expect_value_for="$a"
            ;;
        -c)
            has_c=1
            ;;
        -E | -S | -M | -MM)
            has_special=1
            ;;
        -O*)
            opt_flag="$a"
            ;;
        *.c)
            c_count=$((c_count + 1))
            ;;
    esac
    i=$((i + 1))
done

if [ "$has_c" != "1" ] || [ "$c_count" != "1" ] || [ "$has_special" = "1" ] \
    || [ -z "$out" ] || [ "$out" = "/dev/null" ]; then
    exec "$REAL_CLANG" "$@"
fi

case "$out" in
    *.o) gt_bc="${out%.o}.gt.bc" ;;
    *)   gt_bc="${out}.gt.bc" ;;
esac

# ---------------------------------------------------------------------------
# Step 1 (and its no-deps retry): original args verbatim, except:
#   * the -o value is replaced by the .gt.bc path (appended at the end, so
#     the original -o/-ovalue pair is dropped here),
#   * -flto* is dropped (this wrapper is explicitly non-LTO; -flto combined
#     with -emit-llvm would change the meaning of step 1).
# -c is kept: without it the driver treats -emit-llvm as a link action and
# rejects it.  Dep flags are kept in the primary attempt (see header).
# When $2 is "nodep", dep-generation flags (and their values) are also dropped.
# ---------------------------------------------------------------------------
build_step1_args() {
    local nodep="$1"
    local j=0 b
    STEP1_ARGS=()
    expect_value_for=""
    while [ $j -lt ${#args[@]} ]; do
        b="${args[$j]}"
        if [ -n "$expect_value_for" ]; then
            if [ "$expect_value_for" != "-o" ] \
                && ! { [ "$nodep" = "nodep" ] && \
                       case "$expect_value_for" in -MF | -MT | -MQ | -MJ) true ;; *) false ;; esac; }; then
                STEP1_ARGS+=("$b")
            fi
            expect_value_for=""
            j=$((j + 1))
            continue
        fi
        case "$b" in
            -o)
                expect_value_for="-o"
                ;;
            -o?*)
                : # dropped; replaced by trailing -o below
                ;;
            -flto | -flto=* | -fno-lto)
                : # non-LTO
                ;;
            -MD | -MMD | -MP)
                if [ "$nodep" != "nodep" ]; then STEP1_ARGS+=("$b"); fi
                ;;
            -MF | -MT | -MQ | -MJ)
                if [ "$nodep" != "nodep" ]; then STEP1_ARGS+=("$b"); fi
                expect_value_for="$b"
                ;;
            *)
                # -MFfile/-MTtarget joined forms in nodep mode
                if [ "$nodep" = "nodep" ]; then
                    case "$b" in -MF* | -MT* | -MQ* | -MJ*) j=$((j + 1)); continue ;; esac
                fi
                STEP1_ARGS+=("$b")
                ;;
        esac
        j=$((j + 1))
    done
}

# Collect the original dep flags (with values) for the -E regeneration pass.
declare -a DEP_ARGS=()
expect_value_for=""
j=0
while [ $j -lt ${#args[@]} ]; do
    b="${args[$j]}"
    if [ -n "$expect_value_for" ]; then
        case "$expect_value_for" in
            -MF | -MT | -MQ | -MJ) DEP_ARGS+=("$b") ;;
        esac
        expect_value_for=""
        j=$((j + 1))
        continue
    fi
    case "$b" in
        -MD | -MMD | -MP) DEP_ARGS+=("$b") ;;
        -MF | -MT | -MQ | -MJ) DEP_ARGS+=("$b"); expect_value_for="$b" ;;
        -MF* | -MT* | -MQ* | -MJ*) DEP_ARGS+=("$b") ;;
        -o) expect_value_for="-o" ;;
        -Xclang | -Xlinker | -Xassembler | -mllvm | -target | --target | \
        -arch | -isysroot | --sysroot | -B | -x | -I | -isystem | -iquote | \
        -idirafter | -include | -imacros | -D | -U | -L | -l | -std)
            expect_value_for="$b"
            ;;
    esac
    j=$((j + 1))
done

log "two-step compile: $out -> $gt_bc (opt=$opt_flag)"
build_step1_args primary
set +e
"$REAL_CLANG" "${STEP1_ARGS[@]}" -emit-llvm -o "$gt_bc"
step1_rc=$?
:

if [ "$step1_rc" != "0" ]; then
    log "step1 with dep flags failed (rc=$step1_rc); retrying without dep flags"
    build_step1_args nodep
    set +e
    "$REAL_CLANG" "${STEP1_ARGS[@]}" -emit-llvm -o "$gt_bc"
    step1_rc=$?
    :
    if [ "$step1_rc" != "0" ]; then
        printf 'clang-gt-wrap: WARNING: both step-1 attempts failed for %s; falling back to plain compile\n' "$out" >&2
        exec "$REAL_CLANG" "$@"
    fi
    # Step 1 succeeded without dep flags: regenerate the .d with a -E pass
    # over the same (dep-stripped) arguments plus the original dep flags.
    if [ ${#DEP_ARGS[@]} -gt 0 ]; then
        declare -a DEP_CMD=()
        k=0
        while [ $k -lt ${#STEP1_ARGS[@]} ]; do
            if [ "${STEP1_ARGS[$k]}" = "-c" ]; then
                DEP_CMD+=("-E")
            else
                DEP_CMD+=("${STEP1_ARGS[$k]}")
            fi
            k=$((k + 1))
        done
        set +e
        "$REAL_CLANG" "${DEP_CMD[@]}" "${DEP_ARGS[@]}" -o /dev/null >/dev/null 2>&1
        dep_rc=$?
        :
        if [ "$dep_rc" != "0" ]; then
            printf 'clang-gt-wrap: WARNING: dependency regeneration failed for %s (rc=%s)\n' "$out" "$dep_rc" >&2
        fi
    fi
fi

# ---------------------------------------------------------------------------
# Step 2: backend CodeGen from the .gt.bc only.
# Whitelist approach: carry over only flags that can affect CodeGen/debug
# output for a .bc input.  Everything else (-I/-D/-W/-std/-pipe/-x c/dep
# flags/link flags/...) is dropped: it already took effect in step 1, and
# keeping e.g. `-x c` would make the driver parse the .bc as C source.
# ---------------------------------------------------------------------------
declare -a STEP2_ARGS=()
expect_value_for=""
j=0
while [ $j -lt ${#args[@]} ]; do
    b="${args[$j]}"
    if [ -n "$expect_value_for" ]; then
        case "$expect_value_for" in
            -target | --target | -isysroot | --sysroot | -stdlib | \
            -Xclang | -mllvm | -Xassembler)
                STEP2_ARGS+=("$b")
                ;;
        esac
        expect_value_for=""
        j=$((j + 1))
        continue
    fi
    case "$b" in
        -c | -o | -O*)
            if [ "$b" = "-o" ]; then expect_value_for="-o"; fi
            ;;  # -c/-O replaced below; -o replaced below
        -o?*)
            : # replaced by trailing -o below
            ;;
        -MD | -MMD | -MP | -MF | -MT | -MQ | -MJ)
            if [ "$b" != "-MD" ] && [ "$b" != "-MMD" ] && [ "$b" != "-MP" ]; then
                expect_value_for="$b"
            fi
            ;;
        -MF* | -MT* | -MQ* | -MJ*)
            : # joined dep forms dropped
            ;;
        -flto | -flto=* | -fno-lto | -fuse-ld=*)
            :
            ;;
        -g | -g[0-9]* | -ggdb* | -gline* | -gno* | -grecord* | -gsplit* | -gcodeview | -gcolumn-info | -gno-column-info)
            STEP2_ARGS+=("$b")
            ;;
        -f*)
            STEP2_ARGS+=("$b")
            ;;
        -mllvm | -Xclang | -Xassembler | -target | --target | -isysroot | --sysroot | -stdlib)
            STEP2_ARGS+=("$b")
            expect_value_for="$b"
            ;;
        -m*)
            STEP2_ARGS+=("$b")
            ;;
        --target=* | --sysroot=* | -stdlib=* | -Wa,* | -pthread)
            STEP2_ARGS+=("$b")
            ;;
        -x | -I | -isystem | -iquote | -idirafter | -include | -imacros | \
        -D | -U | -L | -l | -B | -std | -arch | -Xlinker)
            expect_value_for="$b"   # drop flag and its value
            ;;
        -I* | -D* | -U* | -L* | -std=* | -ansi | -pie | -no-pie | -Wl,* | -W* | -pedantic)
            : # preprocess/warning/link-only flags: already consumed in step 1
            ;;
        *.c)
            : # source input replaced by the .gt.bc below
            ;;
        *)
            : # unknown flags are not forwarded to the .bc CodeGen step
            ;;
    esac
    j=$((j + 1))
done

set +e
"$REAL_CLANG" "$opt_flag" -Xclang -disable-llvm-optzns "${STEP2_ARGS[@]}" -c "$gt_bc" -o "$out"
step2_rc=$?
:
exit "$step2_rc"
