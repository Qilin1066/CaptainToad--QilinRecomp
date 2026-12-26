# foreign-headers.sh, for trim-zig.sh and trim-toolchain.sh (sourced):
#   remove_foreign_headers <clang's own include folder> <x86_64|aarch64>
# Takes away the intrinsics of processors the kit never compiles for, about 10
# of clang's 14 MB of headers.
remove_foreign_headers() (
    cd "$1" || exit 1
    rm -rf ppc_wrappers openmp_wrappers llvm_libc_wrappers
    rm -f altivec.h htm*.h amo.h vecintrin.h s390intrin.h hexagon*.h hvx*.h lasxintrin.h lsxintrin.h larchintrin.h msa.h \
          velintrin*.h wasm_simd128.h riscv_*.h sifive_vector.h andes_vector.h spirvintrin.h __clang_spirv_builtins.h \
          arm_sve.h arm_sme.h arm_mve.h arm_cde.h arm_cmse.h arm_neon_sve_bridge.h
    case $2 in
    x86_64) rm -f arm_*.h arm64intr.h armintr.h ;;
    aarch64) rm -f ./*intrin.h ./*intrin0.h cpuid.h mm_malloc.h mm3dnow.h cet.h ./__wmmintrin_*.h ;;
    *) echo "foreign-headers.sh: no processor $2" >&2; exit 2 ;;
    esac
)
