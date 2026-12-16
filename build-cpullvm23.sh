#!/usr/bin/env bash
set -e

SECONDS=0

GREEN='\033[0;32m'
RED='\033[0;31m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m'

export DEVICE="${DEVICE:-r8q}"

PREBUILT_MODE=0
FORCE_RECONFIG=0
FORCE_DTBO=0
ONLY_TARGET=""

while [ $# -gt 0 ]; do
    case "$1" in
        -p|--prebuilt)
            PREBUILT_MODE=1
            ;;
        -r|--reconfig)
            FORCE_RECONFIG=1
            ;;
        -d|--dtbo)
            FORCE_DTBO=1
            ;;
        -t|--target)
            shift
            ONLY_TARGET="$1"
            ;;
        -h|--help)
            echo "Usage: ./build-cpullvm23.sh [-p|--prebuilt] [-r|--reconfig] [-d|--dtbo] [-t|--target <target>]"
            echo "  -p, --prebuilt         Build and export prebuilts (Image, dtb, dtbo.img, headers) to out/prebuilt-kernel"
            echo "  -r, --reconfig         Force regenerating out/.config from defconfigs"
            echo "  -d, --dtbo             Force rebuilding dtbo.img and dtb"
            echo "  -t, --target <target>  Build only a specific target/directory (e.g. drivers/android/) with the same toolchain"
            exit 0
            ;;
        *)
            ;;
    esac
    shift
done

# ===== AnyKernel3 =====
AK3_REPO="https://github.com/Lazy-Encrypted/AnyKernel3"
AK3_BRANCH="${AK3_BRANCH:-oplus}"

CPULLVM_VERSION="${CPULLVM_VERSION:-23.1.0}"
CPULLVM_URL="${CPULLVM_URL:-https://github.com/qualcomm/cpullvm-toolchain/releases/download/cpullvm-${CPULLVM_VERSION}/cpullvm-${CPULLVM_VERSION}-Linux-x86_64-Ubuntu24.tar.xz}"

ZIPNAME="not-$(date '+%Y%m%d')-cpullvm23.zip"
TC_DIR="${TC_DIR:-$(pwd)/tc/sdclang23}"
if [ "$PREBUILT_MODE" -eq 1 ]; then
    DEFCONFIG="vendor/kona-perf_defconfig vendor/samsung/kona-sec-common.config vendor/samsung/$DEVICE.config vendor/not/localversion.config vendor/extra/sdclang.config"
else
    DEFCONFIG="vendor/kona-perf_defconfig vendor/samsung/kona-sec-common.config vendor/samsung/$DEVICE.config vendor/not/ksu.config vendor/not/localversion.config vendor/extra/sdclang.config"
fi

OUT_DIR="$(pwd)/out"
BOOT_DIR="$OUT_DIR/arch/arm64/boot"
DTS_DIR="$BOOT_DIR/dts/vendor/qcom"
PREBUILT_DIR="$OUT_DIR/prebuilt-kernel"
LTO_CACHE_DIR="$OUT_DIR/.thinlto-cache"
CONFIG_HASH_FILE="$OUT_DIR/.defconfig.sha256"

if test -z "$(git rev-parse --show-cdup 2>/dev/null)" &&
   head=$(git rev-parse --verify HEAD 2>/dev/null); then
    ZIPNAME="not-$(date '+%Y%m%d')-$(echo "$head" | cut -c1-12)-cpullvm23-$DEVICE.zip"
fi

if [ ! -e KernelSU/kernel/Makefile ]; then
    git submodule update --init --recursive
fi

if ! [ -d "$TC_DIR/bin" ]; then
    echo -e "${YELLOW}Qualcomm CPULLVM ${CPULLVM_VERSION} not found at $TC_DIR! Downloading...${NC}"
    mkdir -p "$TC_DIR"
    if ! curl -fL "$CPULLVM_URL" | tar -xJ -C "$TC_DIR" --strip-components=1; then
        echo -e "${RED}Failed to download or extract CPULLVM ${CPULLVM_VERSION}!${NC}"
        rm -rf "$TC_DIR"
        exit 1
    fi
    echo -e "${GREEN}Qualcomm CPULLVM ${CPULLVM_VERSION} ready!${NC}"
fi

mkdir -p "$(pwd)/bin" "$OUT_DIR" "$LTO_CACHE_DIR"

if ! command -v python >/dev/null 2>&1 && command -v python3 >/dev/null 2>&1; then
    ln -sf "$(command -v python3)" "$(pwd)/bin/python"
fi

# Transparent wrapper to enable ThinLTO cache without breaking "LD=ld.lld" checks in Makefile
cat > "$(pwd)/bin/ld.lld" <<WRAP
#!/usr/bin/env bash
use_cache=1
for a in "\$@"; do
    case "\$a" in
        -r|--relocatable|--version|-v|--help|--thinlto-cache-dir*)
            use_cache=0
            break
            ;;
    esac
done
if [ "\$use_cache" -eq 1 ]; then
    exec "$TC_DIR/bin/ld.lld" --thinlto-cache-dir="$LTO_CACHE_DIR" --thinlto-cache-policy=cache_size_bytes=2g "\$@"
else
    exec "$TC_DIR/bin/ld.lld" "\$@"
fi
WRAP
chmod +x "$(pwd)/bin/ld.lld"

if [ -x /usr/bin/clang ] && [ -x /usr/bin/clang++ ]; then
    HOST_CC=/usr/bin/clang
    HOST_CXX=/usr/bin/clang++
else
    HOST_CC=gcc
    HOST_CXX=g++
fi

export PATH="$(pwd)/bin:$TC_DIR/bin:$PATH"

# Automatically use ccache if installed
if command -v ccache >/dev/null 2>&1; then
    export CCACHE_BASEDIR="$(pwd)"
    export CCACHE_SLOPPINESS="time_macros,include_file_mtime"
    KBUILD_CC="ccache clang"
    echo -e "${GREEN}ccache enabled (${KBUILD_CC})${NC}"
else
    KBUILD_CC="clang"
fi

MAKE_ARGS=(
    -j"$(nproc --all)"
    HOSTCC="$HOST_CC"
    HOSTCXX="$HOST_CXX"
    O=out
    CC="$KBUILD_CC"
    ARCH=arm64
    LD=ld.lld
    LD_COMPAT=ld.lld
    AS=llvm-as
    AR=llvm-ar
    NM=llvm-nm
    OBJCOPY=llvm-objcopy
    OBJDUMP=llvm-objdump
    STRIP=llvm-strip
    CROSS_COMPILE=aarch64-linux-gnu-
    CROSS_COMPILE_ARM32=arm-linux-gnueabi-
    LLVM=1
    LLVM_IAS=1
)

# Only regenerate out/.config if missing, if --reconfig was passed, or if any config fragment changed
CUR_CONFIG_HASH=$(
    {
        echo "MODE=$PREBUILT_MODE DEVICE=$DEVICE DEFCONFIG=$DEFCONFIG"
        for cfg in $DEFCONFIG; do
            [ -f "arch/arm64/configs/$cfg" ] && sha256sum "arch/arm64/configs/$cfg"
        done
    } | sha256sum | awk '{print $1}'
)

if [ "$FORCE_RECONFIG" -eq 1 ] || [ ! -f "$OUT_DIR/.config" ] || [ ! -f "$CONFIG_HASH_FILE" ] || [ "$(cat "$CONFIG_HASH_FILE")" != "$CUR_CONFIG_HASH" ]; then
    echo -e "${YELLOW}Configuring kernel with: $DEFCONFIG${NC}"
    make O=out ARCH=arm64 HOSTCC="$HOST_CC" HOSTCXX="$HOST_CXX" CC=clang LD=ld.lld LLVM=1 LLVM_IAS=1 $DEFCONFIG
    make O=out ARCH=arm64 HOSTCC="$HOST_CC" HOSTCXX="$HOST_CXX" CC=clang LD=ld.lld LLVM=1 LLVM_IAS=1 olddefconfig
    echo "$CUR_CONFIG_HASH" > "$CONFIG_HASH_FILE"
else
    echo -e "${GREEN}Reusing existing out/.config (unchanged defconfig). Use -r to force reconfig.${NC}"
fi

# Partial target build mode using the exact same toolchain and flags
if [ -n "$ONLY_TARGET" ]; then
    echo -e "\n${YELLOW}Building target only: $ONLY_TARGET${NC}\n"
    make "${MAKE_ARGS[@]}" "$ONLY_TARGET"
    echo -e "\n${GREEN}Target $ONLY_TARGET completed in $((SECONDS / 60))m $((SECONDS % 60))s!${NC}"
    exit 0
fi

echo -e "\n${YELLOW}Starting incremental compilation...${NC}\n"

# Only rebuild dtbo.img if missing, if --dtbo was passed, or if any dts/dtsi/.config is newer
NEED_DTBO=0
if [ "$FORCE_DTBO" -eq 1 ] || [ ! -f "$BOOT_DIR/dtbo.img" ]; then
    NEED_DTBO=1
elif [ "$OUT_DIR/.config" -nt "$BOOT_DIR/dtbo.img" ] ||
     [ -n "$(find arch/arm64/boot/dts -type f \( -name '*.dts' -o -name '*.dtsi' \) -newer "$BOOT_DIR/dtbo.img" -print -quit 2>/dev/null)" ]; then
    NEED_DTBO=1
fi

if [ "$NEED_DTBO" -eq 1 ]; then
    make "${MAKE_ARGS[@]}" Image dtbo.img
else
    echo -e "${GREEN}Reusing existing dtbo.img (no DTS changes).${NC}"
    make "${MAKE_ARGS[@]}" Image
fi

if [ -f "$BOOT_DIR/Image" ]; then
    echo -e "${GREEN}Kernel Image found!${NC}"

    if [ -d "$DTS_DIR" ]; then
        if [ ! -f "$BOOT_DIR/dtb" ] || [ "$NEED_DTBO" -eq 1 ] ||
           [ -n "$(find "$DTS_DIR" -type f -name '*.dtb' -newer "$BOOT_DIR/dtb" -print -quit 2>/dev/null)" ]; then
            echo -e "${BLUE}Generating dtb from $DTS_DIR...${NC}"
            cat $(find "$DTS_DIR" -type f -name "*.dtb" | sort) > "$BOOT_DIR/dtb"
        else
            echo -e "${GREEN}Reusing existing dtb.${NC}"
        fi

        if [ -f "$BOOT_DIR/dtb" ]; then
            echo -e "${GREEN}dtb ready!${NC}"
        else
            echo -e "${RED}Failed to generate dtb! Check if dtbs were compiled.${NC}"
            exit 1
        fi
    else
        echo -e "${RED}DTS directory not found. Compilation might be incomplete.${NC}"
        exit 1
    fi
else
    echo -e "\n${RED}Compilation failed! Image not found.${NC}"
    exit 1
fi

if [ "$PREBUILT_MODE" -eq 1 ]; then
    echo -e "\n${YELLOW}Prebuilt mode enabled! Preparing files in $PREBUILT_DIR...${NC}\n"
    rm -rf "$PREBUILT_DIR"
    mkdir -p "$PREBUILT_DIR/kernel-headers"

    echo -e "${BLUE}Installing kernel headers...${NC}"
    make "${MAKE_ARGS[@]}" INSTALL_HDR_PATH="$PREBUILT_DIR/kernel-headers" headers_install

    find "$PREBUILT_DIR/kernel-headers" \( -name "..install.cmd" -o -name ".install" \) -delete 2>/dev/null || true

    if [ -d "$PREBUILT_DIR/kernel-headers/include" ]; then
        cp -rn "$PREBUILT_DIR/kernel-headers/include/"* "$PREBUILT_DIR/kernel-headers/" 2>/dev/null || true
    fi

    echo -e "${BLUE}Copying Image, dtb, and dtbo.img...${NC}"
    cp "$BOOT_DIR/Image" "$PREBUILT_DIR/Image"
    cp "$BOOT_DIR/dtb" "$PREBUILT_DIR/dtb"
    cp "$BOOT_DIR/dtbo.img" "$PREBUILT_DIR/dtbo.img"

    echo -e "\n${GREEN}Prebuilt files generated successfully in $PREBUILT_DIR:${NC}"
    ls -la "$PREBUILT_DIR"
else
    if ! [ -d AnyKernel3 ]; then
        echo "[*] Cloning AnyKernel3 for $DEVICE"
        git clone -q -b "$AK3_BRANCH" "$AK3_REPO" --depth=1 AnyKernel3 || exit 1
    fi

    echo -e "Preparing zip...\n"

    cp "$BOOT_DIR/dtbo.img" AnyKernel3/dtbo.img
    cp "$BOOT_DIR/Image" AnyKernel3/Image
    cp "$BOOT_DIR/dtb" AnyKernel3/dtb
    rm -f "$ZIPNAME"

    if command -v zip >/dev/null 2>&1; then
        (cd AnyKernel3 && zip -r9 "../$ZIPNAME" * -x .git README.md '*placeholder')
    else
        python3 - "$ZIPNAME" <<'PYEOF'
import os, sys, zipfile
zpath = sys.argv[1]
skip = {'.git', 'README.md', 'placeholder'}
with zipfile.ZipFile(zpath, 'w', zipfile.ZIP_DEFLATED) as zf:
    for root, dirs, files in os.walk('AnyKernel3'):
        dirs[:] = [d for d in dirs if d not in skip]
        for fn in files:
            if fn in skip:
                continue
            full = os.path.join(root, fn)
            zf.write(full, os.path.relpath(full, 'AnyKernel3'))
PYEOF
    fi
fi

echo -e "\n${GREEN}Completed in $((SECONDS / 60)) minute(s) and $((SECONDS % 60)) second(s)!${NC}"
if [ "$PREBUILT_MODE" -eq 1 ]; then
    echo -e "${GREEN}Prebuilt kernel saved to: $PREBUILT_DIR${NC}"
else
    echo -e "${GREEN}Zip: $ZIPNAME${NC}"
fi
