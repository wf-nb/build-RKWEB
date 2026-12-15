#!/usr/bin/env bash
# rkweb 固件编译脚本 —— 一块板子 = board/<SoC>/<板子>/
#
#   ./build.sh -l                      列出所有板子（按 SoC 分组）
#   ./build.sh dc-a588                 编 DC-A588（板名不重复时可以只写板名）
#   ./build.sh rk3588/dc-a588 --tag v2 编 DC-A588，产物名带 -v2
#   ./build.sh rk3576/demo             编 RK3576 示范板
#   ./build.sh x0 --no-pack            只编译，不打包
#   ./build.sh x10 --no-build          不编译，只把已有 uboot.img 重新打包
#
# 板级差异全部放在 board/<SoC>/<板子>/ 下：board.conf + files/（按树内路径摆）。
# 每次编译前会把 files/ 覆盖进 work/uboot-bsp-v5，所以改板子改 board/ 里的文件，
# 树里那份是同步过去的副本。

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TREE="$ROOT/work/uboot-bsp-v5"
OUT="$ROOT/out"
FULL_SIZE=16777216
IDB_OFF=0x8000
FIT_OFF=0x800000
# idblock 格式：rksd = 平铺（eMMC/SD），rkspi = 每 4KB 只用前 2KB（SPI NOR
# 的 BootROM 只认这种，见 tools/rkspi.c 头注释）；board.conf 里可覆盖。
IDB_TYPE="${IDB_TYPE:-rksd}"
# 这三条是 MMC 板的默认值，board.conf 里可以覆盖（例如 SPI NOR 板：
# IDB_OFF=0x0、IDB_TYPE=rkspi、FIT_OFF=0x800000、FULL_SIZE=16777216）

# 板名 -> 板子目录。先认 "SoC/板子"，再认唯一的 "板子"。
# 0=成功（打印目录） 1=找不到 2=有歧义（候选已打到 stderr）
find_board() {
	local want="$1" f d hits=()
	if [ -f "$ROOT/board/$want/board.conf" ]; then
		echo "$ROOT/board/$want"
		return 0
	fi
	for f in "$ROOT"/board/*/"$want"/board.conf; do
		[ -f "$f" ] && hits+=("$(dirname "$f")")
	done
	case "${#hits[@]}" in
	0) return 1 ;;
	1) echo "${hits[0]}"; return 0 ;;
	*)
		echo "板名 $want 不唯一，请写成 SoC/板名：" >&2
		for d in "${hits[@]}"; do echo "  ${d#"$ROOT"/board/}" >&2; done
		return 2 ;;
	esac
}

list_boards() {
	local soc d socname head
	echo "可用板子："
	for soc in "$ROOT"/board/*/; do
		[ -d "$soc" ] || continue
		[ -f "$soc/board.conf" ] && continue	# 只认 SoC/板子 两级
		socname="$(basename "${soc%/}")"
		head=0
		for d in "$soc"*/; do
			[ -f "$d/board.conf" ] || continue
			if [ "$head" = 0 ]; then
				echo "  $socname"
				head=1
			fi
			(
				NAME=""; DESC=""; DEFCONFIG=""
				. "$d/board.conf"
				printf '    %-22s %-20s %s\n' \
					"$socname/$(basename "${d%/}")" "$DEFCONFIG" "$DESC"
			)
		done
	done
}

usage() {
	cat <<'EOF'
用法：
  ./build.sh -l                         列出所有板子（按 SoC 分组）
  ./build.sh <板子> [选项]               编这块板
  ./build.sh <SoC>/<板子> [选项]         板名重名时用这种写法

选项：
  --tag <T>      产物名加后缀 -<T>
  --no-build     不编译，只重新打包已有的 uboot.img
  --no-pack      只编译，不打包
EOF
	echo
	list_boards
}

[ $# -ge 1 ] || { usage; exit 1; }
case "$1" in
	-l|--list) list_boards; exit 0 ;;
	-h|--help) usage; exit 0 ;;
esac

BOARD_SPEC="$1"; shift
TAG=""
DO_BUILD=1
DO_PACK=1
while [ $# -gt 0 ]; do
	case "$1" in
		--tag)      TAG="${2:-}"; shift 2 ;;
		--no-build) DO_BUILD=0; shift ;;
		--no-pack)  DO_PACK=0; shift ;;
		*) echo "未知参数: $1"; usage; exit 1 ;;
	esac
done

# 环境变量 DDR_BIN 仍然可以临时覆盖 board.conf 里的值
ENV_DDR_BIN="${DDR_BIN:-}"

BDIR=""
rc=0
BDIR="$(find_board "$BOARD_SPEC")" || rc=$?
if [ "$rc" -ne 0 ]; then
	[ "$rc" -eq 2 ] || { echo "没有这个板子: $BOARD_SPEC"; echo; list_boards; }
	exit 1
fi

NAME=""; DESC=""; DEFCONFIG=""; INI=""; DIST=""; SOC=""; DDR_BIN=""; TARGETS=""
. "$BDIR/board.conf"
SOC="${SOC:-$(basename "$(dirname "$BDIR")")}"
DIST="${DIST:-$NAME}"
[ -n "$ENV_DDR_BIN" ] && DDR_BIN="$ENV_DDR_BIN"
# 布局项允许临时用环境变量覆盖，方便一晚上出多个对照包
IDB_TYPE="${ENV_IDB_TYPE:-$IDB_TYPE}"
IDB_OFFS="${ENV_IDB_OFFS:-${IDB_OFFS:-}}"

case "$DDR_BIN" in
	/*) DDR_PATH="$DDR_BIN" ;;
	"") DDR_PATH="" ;;
	*)  DDR_PATH="$ROOT/$DDR_BIN" ;;
esac

if [ ! -d "$TREE" ]; then
	echo "找不到 U-Boot 树: $TREE"; exit 1
fi

# 工具链：没就位就先解包（work/dist 里有 tar 就不联网，见 deps.lock）
if ! "$ROOT/tools/get-toolchain.sh" --check >/dev/null 2>&1; then
	echo "==> 工具链未就位，调用 tools/get-toolchain.sh"
	"$ROOT/tools/get-toolchain.sh" || exit 1
	echo
fi

echo "==> 板子      $SOC/$NAME  ($DESC)"
echo "==> 目录      ${BDIR#"$ROOT"/}"
echo "==> defconfig $DEFCONFIG   ini $INI"
[ -n "$DDR_PATH" ] && echo "==> ddr bin   ${DDR_PATH#"$ROOT"/}"

if [ -d "$BDIR/files" ] && [ -n "$(ls -A "$BDIR/files" 2>/dev/null)" ]; then
	echo "==> 同步板级文件 ${BDIR#"$ROOT"/}/files -> work/uboot-bsp-v5"
	cp -a "$BDIR/files/." "$TREE/"
fi

if [ "$DO_BUILD" = 1 ]; then
	echo "==> 编译"
	cd "$TREE"
	rm -f uboot.img u-boot.its u-boot.dtb u-boot.bin
	./make.sh "$DEFCONFIG" "$INI"
	cd "$ROOT"
fi

if [ ! -f "$TREE/uboot.img" ]; then
	echo "没有产出 $TREE/uboot.img"; exit 1
fi
# idblock = DDR 初始化 bin + 本树自己编的 SPL。
# 不能用 ./make.sh --idblock：它按 <SoC>MINIALL_V5.ini 塞的是 rkbin 里官方
# 预编译的 spl_v5_v1.00.bin，加载不了我们这套 16M 布局（实测直接掉 maskrom）。
# 也不能复用旧的 idblock.bin：树重编后 SPL 变了，旧 idblock 里的 SPL 就对不上。
[ -n "$DDR_PATH" ] || { echo "board.conf 里没有 DDR_BIN"; exit 1; }
[ -f "$DDR_PATH" ] || { echo "找不到 DDR bin: $DDR_PATH"; exit 1; }
[ -f "$TREE/spl/u-boot-spl.bin" ] || { echo "缺少 $TREE/spl/u-boot-spl.bin，先编译"; exit 1; }
echo "==> 生成 idblock（ddr bin + 本树 SPL，-n $SOC，-T $IDB_TYPE）"
cd "$TREE"
./tools/mkimage -n "$SOC" -T "$IDB_TYPE" -d "$DDR_PATH:spl/u-boot-spl.bin" idblock.bin
./tools/mkimage -l idblock.bin | sed 's/^/    /'
# 板级修正钩子：擦写工具会往 IDB 头里压 "SNOR" 块，把事先算好的 SHA256 弄坏，
# 这里按实测值预先填好并重算哈希（详见 board/.../idb-fixup.py 头注释）。
if [ -f "$BDIR/idb-fixup.py" ]; then
	echo "==> 修正 idblock 头（SNOR 块 + 重算 SHA256）"
	python3 "$BDIR/idb-fixup.py" idblock.bin \
		${IDB_BOOT_FLAG:+--boot-flag "$IDB_BOOT_FLAG"} \
		${IDB_SNOR:+--snor "$IDB_SNOR"}
fi
cd "$ROOT"

[ "$DO_PACK" = 1 ] || exit 0

mkdir -p "$OUT"
SUFFIX=""
[ -n "$TAG" ] && SUFFIX="-$TAG"
FULL="$OUT/${DIST}-rkweb-$(($FULL_SIZE / 1048576))m${SUFFIX}.img"
FIT="$OUT/${DIST}-uboot${SUFFIX}.img"

python3 - "$TREE/idblock.bin" "$TREE/uboot.img" "$FULL" "$FULL_SIZE" "$FIT_OFF" "${IDB_OFFS:-$IDB_OFF ${IDB_OFF2:-}}" <<'PYEOF'
import sys
idb_p, fit_p, out_p, size, fit_off, offs = sys.argv[1:7]
idb = open(idb_p, "rb").read()
fit = open(fit_p, "rb").read()
size, fit_off = int(size, 0), int(fit_off, 16)
buf = bytearray(size)
# idblock 可以放多份（BootROM 的偏移不确定时，几个候选位置都放，谁被读到谁生效）
for o in offs.split():
    o = int(o, 16)
    if o + len(idb) > fit_off:
        sys.exit("idblock @0x%x + %#x 压到 FIT @0x%x 上了" % (o, len(idb), fit_off))
    buf[o:o + len(idb)] = idb
    print("   idblock @0x%x" % o)
buf[fit_off:fit_off + len(fit)] = fit
open(out_p, "wb").write(buf)
print("   idblock %d B x %d 份 + FIT %d B -> %dMiB" %
      (len(idb), len(offs.split()), len(fit), size >> 20))
PYEOF

cp -f "$TREE/uboot.img" "$FIT"

echo
echo "==> 产物"
for f in "$FULL" "$FIT"; do
	printf '  %-44s %10s B  %s\n' "$(basename "$f")" "$(stat -c%s "$f")" "$(sha256sum "$f" | cut -d' ' -f1)"
done
echo
echo "   整包：maskrom 写 0x0（含 GPT/分区表）    FIT：写 $FIT_OFF"
