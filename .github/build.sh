#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C

# Path & konfigurasi
if ROOT_DIR="$(git rev-parse --show-toplevel 2>/dev/null)"; then
    :
else
    SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    [[ "$(basename "$SCRIPT_DIR")" == ".github" ]] && ROOT_DIR="$(dirname "$SCRIPT_DIR")" || ROOT_DIR="$SCRIPT_DIR"
fi
cd "$ROOT_DIR"

DEVICE_NAME="${1:-${DEVICE_NAME:-a72q}}"
KSU_VARIANT="${KSU_VARIANT:-ksu}"
CLEAN_BUILD="${CLEAN_BUILD:-0}"
USE_CCACHE="${USE_CCACHE:-0}"
MAKE_JOBS="${MAKE_JOBS:-$(nproc)}"
PACK_DTB="${PACK_DTB:-1}"
PACK_DTBO="${PACK_DTBO:-1}"
BUILD_BOOT_IMG="${BUILD_BOOT_IMG:-1}"
BUILD_DTBO_IMG="${BUILD_DTBO_IMG:-1}"
NO_ERROR_ON_MISMATCH="${NO_ERROR_ON_MISMATCH:-y}"
BUILD_VERBOSE="${BUILD_VERBOSE:-0}"

OUT_DIR="${OUT_DIR:-$ROOT_DIR/out}"
LOG="${LOG_PATH:-$ROOT_DIR/build.log}"
BUILD_STAMP="$(TZ='Asia/Jakarta' date '+%Y%m%d-%H%M')"

MKBOOTIMG_DIR="${MKBOOTIMG_DIR:-$ROOT_DIR/mkbootimg}"
MKBOOTIMG="$MKBOOTIMG_DIR/mkbootimg.py"
BOOT_RAMDISK_DIR="${BOOT_RAMDISK_DIR:-$ROOT_DIR/boot}"
ANYKERNEL_DIR="${ANYKERNEL_DIR:-$ROOT_DIR/AnyKernel3}"
ANYKERNEL_REPO="${ANYKERNEL_REPO:-https://github.com/osm0sis/AnyKernel3.git}"
ANYKERNEL_BRANCH="${ANYKERNEL_BRANCH:-master}"
DTB_REL_PATH="${DTB_REL_PATH:-arch/arm64/boot/dts/qcom/atoll-ab-idp.dtb}"

is_enabled() {
    case "${1,,}" in
        1|true|yes|y|on) return 0 ;;
        *) return 1 ;;
    esac
}

log() {
    printf '\n[%s] %s\n' "$(TZ='Asia/Jakarta' date '+%H:%M:%S')" "$1" | tee -a "$LOG"
}

export_env() {
    if [[ -n "${GITHUB_ENV:-}" ]]; then
        printf '%s\n' "$@" >> "$GITHUB_ENV"
    fi
}

# Resolusi target, varian, dan defconfig
case "$DEVICE_NAME" in
    a72q)
        DEVICE_LABEL="Samsung Galaxy A72"
        BOARD_NAME="SRPTJ06B011"
        ;;
    a52q)
        DEVICE_LABEL="Samsung Galaxy A52"
        BOARD_NAME="SRPTH31C002"
        ;;
    *)
        echo "Target device tidak valid: $DEVICE_NAME | pilih a72q atau a52q"
        exit 1
        ;;
esac

case "$KSU_VARIANT" in
    ksu)            VARIANT_TAG="ksu" ;;
    vanilla|nonksu) VARIANT_TAG="vanilla" ;;
    *)
        echo "Varian KSU tidak valid: $KSU_VARIANT | gunakan ksu atau vanilla"
        exit 1
        ;;
esac

DEFCONFIG_TARGETS=()
if [[ -n "${DEFCONFIG_LIST:-}" ]]; then
    read -r -a DEFCONFIG_TARGETS <<< "$DEFCONFIG_LIST"
elif [[ -f "$ROOT_DIR/arch/arm64/configs/vendor/samsung/${DEVICE_NAME}_defconfig" ]]; then
    DEFCONFIG_TARGETS=("vendor/samsung/${DEVICE_NAME}_defconfig")
elif [[ -f "$ROOT_DIR/arch/arm64/configs/vendor/samsung/sm7125_defconfig" && -f "$ROOT_DIR/arch/arm64/configs/vendor/samsung/${DEVICE_NAME}.config" ]]; then
    DEFCONFIG_TARGETS=("vendor/samsung/sm7125_defconfig" "vendor/samsung/${DEVICE_NAME}.config")
else
    echo "Defconfig tidak ditemukan untuk $DEVICE_NAME di arch/arm64/configs/vendor/samsung/"
    exit 1
fi
DEFCONFIG_LABEL="${DEFCONFIG_TARGETS[*]}"

# Toolchain & compiler flags
if [[ -n "${TOOLCHAIN_DIR:-}" && -d "$TOOLCHAIN_DIR" ]]; then
    export PATH="$TOOLCHAIN_DIR:$PATH"
elif [[ -d "$ROOT_DIR/llvm-aosp/bin" ]]; then
    export PATH="$ROOT_DIR/llvm-aosp/bin:$PATH"
fi

if ! command -v clang >/dev/null 2>&1; then
    echo "Toolchain Clang tidak ditemukan di PATH maupun llvm-aosp/bin."
    exit 1
fi

CLANG_FULL="$(clang --version | head -n 1)"
CLANG_VER="$(printf '%s' "$CLANG_FULL" | grep -oE '[0-9]+\.[0-9]+\.[0-9]+' | head -n 1 || true)"
CLANG_REV="$(printf '%s' "$CLANG_FULL" | grep -oE '\br[0-9]+[a-z]*\b' | head -n 1 || true)"
if [[ -z "$CLANG_REV" && -n "${CLANG_TAG:-}" ]]; then
    CLANG_REV="$(printf '%s' "$CLANG_TAG" | grep -oE 'r[0-9]+[a-z]*' | head -n 1 || true)"
fi
CLANG_VER="${CLANG_VER:-unknown}"

CC_BIN="clang"
if is_enabled "$USE_CCACHE" && command -v ccache >/dev/null 2>&1; then
    CC_BIN="ccache clang"
fi

MAKE_FLAGS=(
    -j"$MAKE_JOBS"
    O="$OUT_DIR"
    ARCH=arm64
    SUBARCH=arm64
    CC="$CC_BIN"
    CLANG_TRIPLE="${CLANG_TRIPLE:-aarch64-linux-gnu-}"
    LLVM=1
    LLVM_IAS=1
    LD=ld.lld
    AR=llvm-ar
    NM=llvm-nm
    OBJCOPY=llvm-objcopy
    OBJDUMP=llvm-objdump
    STRIP=llvm-strip
    READELF=llvm-readelf
    KBUILD_BUILD_USER="${KBUILD_BUILD_USER:-UlumDepl}"
    KBUILD_BUILD_HOST="${KBUILD_BUILD_HOST:-piko}"
    CONFIG_NO_ERROR_ON_MISMATCH="$NO_ERROR_ON_MISMATCH"
    V="$BUILD_VERBOSE"
)

if [[ -n "${CROSS_COMPILE:-}" ]]; then
    MAKE_FLAGS+=(CROSS_COMPILE="$CROSS_COMPILE")
elif command -v aarch64-linux-android-gcc >/dev/null 2>&1; then
    MAKE_FLAGS+=(CROSS_COMPILE=aarch64-linux-android-)
else
    MAKE_FLAGS+=(CROSS_COMPILE=aarch64-linux-gnu-)
fi

if [[ -n "${CROSS_COMPILE_ARM32:-}" ]]; then
    MAKE_FLAGS+=(CROSS_COMPILE_ARM32="$CROSS_COMPILE_ARM32")
elif command -v arm-linux-androideabi-gcc >/dev/null 2>&1; then
    MAKE_FLAGS+=(CROSS_COMPILE_ARM32=arm-linux-androideabi-)
elif command -v arm-linux-gnueabi-gcc >/dev/null 2>&1; then
    MAKE_FLAGS+=(CROSS_COMPILE_ARM32=arm-linux-gnueabi-)
fi

ZIP_NAME="PikoKernel-${DEVICE_NAME}-${VARIANT_TAG}-${BUILD_STAMP}.zip"
ZIP_PATH="$ROOT_DIR/$ZIP_NAME"
BOOT_IMG_NAME="boot-${DEVICE_NAME}-${VARIANT_TAG}-${BUILD_STAMP}.img"
BOOT_IMG_PATH="$ROOT_DIR/$BOOT_IMG_NAME"
DTBO_IMG_NAME="dtbo-${DEVICE_NAME}-${VARIANT_TAG}-${BUILD_STAMP}.img"
DTBO_IMG_PATH="$ROOT_DIR/$DTBO_IMG_NAME"
BROKEN_PIPE_COUNT="0"

export_env \
    "DEVICE_NAME=$DEVICE_NAME" \
    "DEVICE_LABEL=$DEVICE_LABEL" \
    "VARIANT_TAG=$VARIANT_TAG" \
    "DEFCONFIG=$DEFCONFIG_LABEL" \
    "CLANG_FULL=$CLANG_FULL" \
    "CLANG_VER=$CLANG_VER" \
    "CLANG_REV=$CLANG_REV" \
    "LOG_PATH=$LOG"

# Guard agar rm -rf tidak pernah menyentuh root source atau cache toolchain
safe_clean_out() {
    local out_abs root_abs clang_abs ccache_abs
    out_abs="$(realpath -m "$OUT_DIR")"
    root_abs="$(realpath -m "$ROOT_DIR")"
    clang_abs="$(realpath -m "$ROOT_DIR/llvm-aosp")"
    ccache_abs="$(realpath -m "$ROOT_DIR/.ccache")"

    if [[ -z "$out_abs" || "$out_abs" == "/" || "$out_abs" == "$root_abs" || "$out_abs" == "$clang_abs" || "$out_abs" == "$clang_abs/"* || "$out_abs" == "$ccache_abs" || "$out_abs" == "$ccache_abs/"* ]]; then
        echo "OUT_DIR tidak aman untuk dihapus: $out_abs"
        exit 1
    fi
    rm -rf "$out_abs"
    log "Clean build aktif: membersihkan $out_abs"
}

# Fungsi pipeline
build_kernel() {
    log "Toolchain: $CLANG_FULL"
    log "Target: $DEVICE_NAME | Variant: $VARIANT_TAG | Defconfig: $DEFCONFIG_LABEL | Jobs: $MAKE_JOBS | CC: $CC_BIN"

    make "${MAKE_FLAGS[@]}" "${DEFCONFIG_TARGETS[@]}" 2>&1 | tee -a "$LOG"

    if [[ "$VARIANT_TAG" == "ksu" ]]; then
        bash "$ROOT_DIR/scripts/config" --file "$OUT_DIR/.config" -e KSU
    else
        bash "$ROOT_DIR/scripts/config" --file "$OUT_DIR/.config" -d KSU
    fi
    bash "$ROOT_DIR/scripts/config" --file "$OUT_DIR/.config" -e IKCONFIG -e IKCONFIG_PROC
    make "${MAKE_FLAGS[@]}" olddefconfig 2>&1 | tee -a "$LOG"

    if [[ "$VARIANT_TAG" == "ksu" ]]; then
        grep -q "^CONFIG_KSU=y" "$OUT_DIR/.config" || {
            echo "CONFIG_KSU=y gagal diterapkan pada .config" | tee -a "$LOG"
            exit 1
        }
    elif grep -qE "^CONFIG_KSU=[ym]" "$OUT_DIR/.config"; then
        echo "CONFIG_KSU masih aktif pada varian vanilla" | tee -a "$LOG"
        exit 1
    fi

    log "Kompilasi kernel: $DEVICE_NAME | $VARIANT_TAG"
    make "${MAKE_FLAGS[@]}" all 2>&1 | tee -a "$LOG"

    BROKEN_PIPE_COUNT="$(grep -c "Broken pipe" "$LOG" || true)"
    if [[ "$BROKEN_PIPE_COUNT" -gt 0 ]]; then
        log "Peringatan: ditemukan ${BROKEN_PIPE_COUNT}x Broken pipe di build.log"
    fi

    if [[ ! -f "$OUT_DIR/arch/arm64/boot/Image" ]]; then
        echo "File Image tidak ditemukan di $OUT_DIR/arch/arm64/boot/Image" | tee -a "$LOG"
        exit 1
    fi
}

build_dtbo() {
    if ! is_enabled "$BUILD_DTBO_IMG"; then
        log "Melewati build dtbo.img karena BUILD_DTBO_IMG=0"
        return 0
    fi

    log "Building dtbo.img"
    mapfile -t DTBO_FILES < <(
        find "$OUT_DIR/arch/arm64/boot/dts/samsung" \
            -name "atoll-sec-${DEVICE_NAME}-eur-overlay-*.dtbo" 2>/dev/null | sort
    )
    if [[ ${#DTBO_FILES[@]} -eq 0 ]]; then
        echo "No DTBO files found" | tee -a "$LOG"
        find "$OUT_DIR/arch/arm64/boot/dts/samsung" -maxdepth 2 -name "*.dtbo" 2>/dev/null | tee -a "$LOG" || true
        exit 1
    fi
    if [[ ! -x "$ROOT_DIR/tools/mkdtimg" ]]; then
        echo "tools/mkdtimg tidak ditemukan atau tidak executable" | tee -a "$LOG"
        exit 1
    fi

    rm -f "$OUT_DIR/dtbo.img" "$DTBO_IMG_PATH"
    "$ROOT_DIR/tools/mkdtimg" create "$OUT_DIR/dtbo.img" --page_size=4096 "${DTBO_FILES[@]}" 2>&1 | tee -a "$LOG"
    cp "$OUT_DIR/dtbo.img" "$DTBO_IMG_PATH"
    test -s "$DTBO_IMG_PATH"
}

check_arm64_image_overlap() {
    local KERNEL_BIN="$1" KERNEL_OFF="$2" TAGS_OFF="$3" DTB_OFF="$4" RAMDISK_OFF="$5"
    local HDR_SIZE FILE_SIZE KERNEL_END

    HDR_SIZE="$(python3 - "$KERNEL_BIN" <<'PY'
import struct, sys
with open(sys.argv[1], 'rb') as f:
    hdr = f.read(64)
print(struct.unpack_from('<Q', hdr, 0x10)[0] if len(hdr) >= 64 and hdr[0x38:0x3c] == b'ARM\x64' else 0)
PY
)"
    FILE_SIZE="$(stat -c%s "$KERNEL_BIN")"
    if [[ "$HDR_SIZE" -gt 0 ]]; then
        KERNEL_END=$(( KERNEL_OFF + HDR_SIZE ))
    else
        KERNEL_END=$(( KERNEL_OFF + FILE_SIZE ))
    fi

    echo "Image: ${FILE_SIZE} B | Header image_size: ${HDR_SIZE} B | End: $(printf '0x%x' "$KERNEL_END")" | tee -a "$LOG"
    if (( KERNEL_END > TAGS_OFF || KERNEL_END > DTB_OFF || KERNEL_END > RAMDISK_OFF )); then
        log "Peringatan boot.img: End $(printf '0x%x' "$KERNEL_END") melewati TAGS=$(printf '0x%x' "$TAGS_OFF") / DTB=$(printf '0x%x' "$DTB_OFF") / RAMDISK=$(printf '0x%x' "$RAMDISK_OFF"). Cek offset stock boot.img sebelum flash."
    fi
}

build_boot() {
    if ! is_enabled "$BUILD_BOOT_IMG"; then
        log "Melewati build boot.img karena BUILD_BOOT_IMG=0"
        return 0
    fi

    log "Building boot.img"
    if [[ ! -f "$MKBOOTIMG" ]]; then
        git clone --depth=1 --quiet https://android.googlesource.com/platform/system/tools/mkbootimg "$MKBOOTIMG_DIR" 2>&1 | tee -a "$LOG"
    fi
    if [[ ! -f "$BOOT_RAMDISK_DIR/ramdisk-${DEVICE_NAME}" ]]; then
        git clone --depth=1 --quiet -b ramdisk https://github.com/frstprjkt/boot_samsung_sm7125 "$BOOT_RAMDISK_DIR" 2>&1 | tee -a "$LOG"
    fi

    local KERNEL_OUT="$OUT_DIR/arch/arm64/boot/Image"
    local RAMDISK="$BOOT_RAMDISK_DIR/ramdisk-${DEVICE_NAME}"
    local DTB_OUT="$OUT_DIR/$DTB_REL_PATH"
    [[ -f "$RAMDISK" ]] || { echo "Ramdisk tidak ditemukan: $RAMDISK" | tee -a "$LOG"; exit 1; }
    [[ -f "$DTB_OUT" ]] || { echo "DTB tidak ditemukan: $DTB_OUT" | tee -a "$LOG"; exit 1; }

    local KERNEL_OFFSET="${KERNEL_OFFSET:-0x00008000}"
    local TAGS_OFFSET="${TAGS_OFFSET:-0x01e00000}"
    local DTB_OFFSET="${DTB_OFFSET:-0x01f00000}"
    local RAMDISK_OFFSET="${RAMDISK_OFFSET:-0x02000000}"
    local CMDLINE="${CMDLINE:-console=null androidboot.hardware=qcom androidboot.memcg=1 lpm_levels.sleep_disabled=1 video=vfb:640x400,bpp=32,memsize=3072000 msm_rtb.filter=0x237 service_locator.enable=1 swiotlb=1 androidboot.usbcontroller=a600000.dwc3 loop.max_part=7 printk.devkmsg=on firmware_class.path=/vendor/firmware_mnt/image}"

    check_arm64_image_overlap "$KERNEL_OUT" "$KERNEL_OFFSET" "$TAGS_OFFSET" "$DTB_OFFSET" "$RAMDISK_OFFSET"

    rm -f "$BOOT_IMG_PATH"
    python3 "$MKBOOTIMG" \
        --header_version "${HEADER_VERSION:-2}" \
        --os_version "${OS_VERSION:-16.0.0}" \
        --os_patch_level "${OS_SPL:-$(date +%Y-%m)}" \
        --kernel "$KERNEL_OUT" \
        --ramdisk "$RAMDISK" \
        --dtb "$DTB_OUT" \
        --pagesize "${PAGESIZE:-4096}" \
        --base "${BASE:-0x00000000}" \
        --kernel_offset "$KERNEL_OFFSET" \
        --ramdisk_offset "$RAMDISK_OFFSET" \
        --second_offset "${SECOND_OFFSET:-0x00000000}" \
        --tags_offset "$TAGS_OFFSET" \
        --dtb_offset "$DTB_OFFSET" \
        --board "$BOARD_NAME" \
        --cmdline "$CMDLINE" \
        --output "$BOOT_IMG_PATH" 2>&1 | tee -a "$LOG"
    test -s "$BOOT_IMG_PATH"
}

write_clean_anykernel_sh() {
    local AK3_SCRIPT="$1"
    cat > "$AK3_SCRIPT" <<EOF
### AnyKernel3 Ramdisk Mod Script
properties() { '
kernel.string=Piko Kernel (${DEVICE_NAME}) by UlumDepl@GitHub
do.devicecheck=1
do.modules=0
do.systemless=1
do.cleanup=1
do.cleanuponabort=0
device.name1=${DEVICE_NAME}
device.name2=
device.name3=
device.name4=
device.name5=
supported.versions=
supported.patchlevels=
supported.vendorpatchlevels=
'; }

BLOCK=/dev/block/bootdevice/by-name/boot;
IS_SLOT_DEVICE=0;
RAMDISK_COMPRESSION=auto;
PATCH_VBMETA_FLAG=auto;

. tools/ak3-core.sh;

split_boot;
flash_boot;
if [ -f "\$home/dtbo.img" ]; then
  if command -v flash_dtbo >/dev/null 2>&1; then
    flash_dtbo;
  elif command -v flash_generic >/dev/null 2>&1; then
    flash_generic dtbo;
  else
    ui_print "Warning: fungsi flash dtbo tidak tersedia di ak3-core.sh";
  fi;
fi;
EOF
    chmod 755 "$AK3_SCRIPT"
}

build_anykernel_zip() {
    log "Building AnyKernel3 ZIP | PACK_DTB=${PACK_DTB} PACK_DTBO=${PACK_DTBO}"
    if [[ ! -d "$ANYKERNEL_DIR" ]]; then
        git clone --depth=1 --quiet -b "$ANYKERNEL_BRANCH" "$ANYKERNEL_REPO" "$ANYKERNEL_DIR" 2>&1 | tee -a "$LOG"
    fi
    [[ -f "$ANYKERNEL_DIR/META-INF/com/google/android/update-binary" ]] || {
        echo "AnyKernel3 tidak valid: update-binary tidak ditemukan" | tee -a "$LOG"
        exit 1
    }

    local STAGE_DIR="$OUT_DIR/ak3_staging"
    local RAW_IMAGE="$OUT_DIR/arch/arm64/boot/Image"
    local DTB_FILE="$OUT_DIR/$DTB_REL_PATH"

    rm -rf "$STAGE_DIR" "$ZIP_PATH"
    mkdir -p "$STAGE_DIR"
    cp -a "$ANYKERNEL_DIR/." "$STAGE_DIR/"
    rm -rf "$STAGE_DIR/.git" "$STAGE_DIR/.github" "$STAGE_DIR/README.md" "$STAGE_DIR/LICENSE"
    rm -f "$STAGE_DIR"/*.zip "$STAGE_DIR"/Image* "$STAGE_DIR"/zImage* "$STAGE_DIR"/dtb* "$STAGE_DIR"/dtbo*

    gzip -n -9 -c "$RAW_IMAGE" > "$STAGE_DIR/Image.gz"
    test -s "$STAGE_DIR/Image.gz"
    echo "Kompresi kernel: $(du -h "$RAW_IMAGE" | cut -f1) Image -> $(du -h "$STAGE_DIR/Image.gz" | cut -f1) Image.gz" | tee -a "$LOG"

    if is_enabled "$PACK_DTB" && [[ -f "$DTB_FILE" ]]; then
        cp "$DTB_FILE" "$STAGE_DIR/dtb"
    fi
    if is_enabled "$PACK_DTBO" && [[ -f "$OUT_DIR/dtbo.img" ]]; then
        cp "$OUT_DIR/dtbo.img" "$STAGE_DIR/dtbo.img"
    fi

    local AK3_SCRIPT="$STAGE_DIR/anykernel.sh"
    if [[ "$ANYKERNEL_REPO" == *"osm0sis/AnyKernel3"* ]]; then
        write_clean_anykernel_sh "$AK3_SCRIPT"
    elif [[ -f "$AK3_SCRIPT" ]]; then
        sed -i -E \
            -e "s|^[[:space:]]*kernel\.string=.*|kernel.string=Piko Kernel (${DEVICE_NAME}) by UlumDepl@GitHub|g" \
            -e "s|^[[:space:]]*device\.name1=.*|device.name1=${DEVICE_NAME}|g" \
            -e "s|^[[:space:]]*device\.name2=.*|device.name2=|g" \
            -e "s|^[[:space:]]*device\.name3=.*|device.name3=|g" \
            -e "s|^[[:space:]]*device\.name4=.*|device.name4=|g" \
            -e "s|^[[:space:]]*device\.name5=.*|device.name5=|g" \
            -e "s|^[[:space:]]*BLOCK=.*|BLOCK=/dev/block/bootdevice/by-name/boot;|g" \
            -e "s|^[[:space:]]*block=.*|block=/dev/block/bootdevice/by-name/boot;|g" \
            -e "s|^[[:space:]]*IS_SLOT_DEVICE=.*|IS_SLOT_DEVICE=0;|g" \
            -e "s|^[[:space:]]*is_slot_device=.*|is_slot_device=0;|g" \
            "$AK3_SCRIPT"
        grep -Eq "^[[:space:]]*(BLOCK|block)=/dev/block/bootdevice/by-name/boot;" "$AK3_SCRIPT" || {
            echo "Gagal mengatur BLOCK=/dev/block/bootdevice/by-name/boot; di anykernel.sh" | tee -a "$LOG"
            exit 1
        }
    else
        write_clean_anykernel_sh "$AK3_SCRIPT"
    fi

    rm -rf "$STAGE_DIR/modules" "$STAGE_DIR/patch" "$STAGE_DIR/ramdisk"

    # Skip re-deflate .gz karena Image.gz sudah terkompresi gzip -9
    (cd "$STAGE_DIR" && zip -r9 -n .gz "$ZIP_PATH" . -x "*.git*" >/dev/null)

    local ZIP_ENTRIES
    ZIP_ENTRIES="$(unzip -Z1 "$ZIP_PATH")"
    for req in "^META-INF/com/google/android/update-binary$" "^anykernel\.sh$" "^Image\.gz$"; do
        grep -qE "$req" <<< "$ZIP_ENTRIES" || {
            echo "Verifikasi ZIP gagal: pola $req tidak ditemukan di $ZIP_NAME" | tee -a "$LOG"
            exit 1
        }
    done
    if grep -qE "^(Image|modules|patch|ramdisk)(/|$)" <<< "$ZIP_ENTRIES"; then
        echo "Verifikasi ZIP gagal: Image mentah atau folder modules/patch/ramdisk masih terbawa di $ZIP_NAME" | tee -a "$LOG"
        exit 1
    fi

    rm -rf "$STAGE_DIR"
    test -s "$ZIP_PATH"
}

# Eksekusi utama & ringkasan artefak
mkdir -p "$(dirname "$LOG")"
rm -f "$LOG"

if is_enabled "$CLEAN_BUILD"; then
    safe_clean_out
elif [[ -f "$OUT_DIR/.config" ]]; then
    log "Incremental build aktif: memakai ulang $OUT_DIR"
fi
mkdir -p "$OUT_DIR"

build_kernel
build_dtbo
build_boot
build_anykernel_zip

KERNEL_REL="$(cat "$OUT_DIR/include/config/kernel.release" 2>/dev/null || echo unknown)"
SUM_TARGETS=("$OUT_DIR/arch/arm64/boot/Image" "$ZIP_PATH")
ZIP_SIZE="$(du -h "$ZIP_PATH" | cut -f1)"
BOOT_SIZE="skipped"
DTBO_SIZE="skipped"

if [[ -f "$BOOT_IMG_PATH" ]]; then
    SUM_TARGETS+=("$BOOT_IMG_PATH")
    BOOT_SIZE="$(du -h "$BOOT_IMG_PATH" | cut -f1)"
fi
if [[ -f "$DTBO_IMG_PATH" ]]; then
    SUM_TARGETS+=("$DTBO_IMG_PATH")
    DTBO_SIZE="$(du -h "$DTBO_IMG_PATH" | cut -f1)"
fi

log "SHA-256 Artefak"
sha256sum "${SUM_TARGETS[@]}" 2>&1 | tee -a "$LOG"

export_env \
    "ZIP_NAME=$ZIP_NAME" \
    "ZIP_PATH=$ZIP_PATH" \
    "BOOT_IMG_NAME=$BOOT_IMG_NAME" \
    "BOOT_IMG_PATH=$BOOT_IMG_PATH" \
    "DTBO_IMG_NAME=$DTBO_IMG_NAME" \
    "DTBO_IMG_PATH=$DTBO_IMG_PATH" \
    "KERNEL_REL=$KERNEL_REL" \
    "BROKEN_PIPE_COUNT=$BROKEN_PIPE_COUNT"

log "Build selesai: $KERNEL_REL | ZIP $ZIP_SIZE | Boot $BOOT_SIZE | DTBO $DTBO_SIZE | Broken pipe ${BROKEN_PIPE_COUNT}x"
