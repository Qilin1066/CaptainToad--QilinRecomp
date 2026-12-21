"""Locate the pinned Android NDK used by the player kit."""

NDK_REVISION = "29.0.14206865"


def ndk_toolchain(ndk):
    ndk = ndk.resolve()
    try:
        revisions = []
        for line in (ndk / "source.properties").read_text(encoding="utf-8-sig").splitlines():
            name, sep, value = line.partition("=")
            if sep and name.strip() == "Pkg.Revision":
                revisions.append(value.strip())
        if revisions != [NDK_REVISION]:
            raise ValueError(f"The device builder requires Android NDK r29 ({NDK_REVISION}) at {ndk}.")
        prebuilt = ndk / "toolchains/llvm/prebuilt"
        roots = [path for path in prebuilt.iterdir() if (path / "sysroot/usr/include").is_dir()
                 and (path / "lib/clang/21").is_dir()]
    except OSError as error:
        raise ValueError(f"Could not read Android NDK files at {ndk}: {error}") from error
    if len(roots) != 1:
        raise ValueError(f"Expected one r29 LLVM toolchain under {prebuilt}, found {len(roots)}.")
    return roots[0]
