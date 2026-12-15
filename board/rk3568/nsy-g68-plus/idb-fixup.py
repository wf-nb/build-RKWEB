#!/usr/bin/env python3
"""修正 idblock 头，让 BootROM 的 SHA256 校验能过。

现象（实测，2026-12-12）：把 `mkimage -T rkspi` 出来的 idblock 用瑞芯微工具
写进 SPI NOR 之后，导出镜像比对，除了 IDB 头 0x30..0x47 这 20 个字节，
其余和源文件逐字节一致 —— 也就是**擦写工具自己在写完后往头里压了一个
"SNOR" 配置块**（53 4E 4F 52 ...），而这个区域正好落在头部哈希的覆盖范围
(0x0..0x600) 里。于是 mkimage 事先算好、存在 0x600 的 SHA256 必然对不上：

    sha256(NOR[0:0x600]) = 73471ced…   ≠   NOR[0x600:0x620] = b9358f52…

RK3568 BootROM 读 IDB 的第一步就是校验这个哈希，不匹配就整份判无效，
直接掉 MaskROM，串口一个字符都不输出 —— 连锁定 DDR 的机会都没有。

这里把该块按实测字节预先填进去，再重算头哈希，写进去以后两边就一致了。
`--boot-flag 0` 是备用方案：把头里的哈希类型改成 0（不做校验），
用于"SNOR 块的数值万一不是常量"的情况。

用法:
    idb-fixup.py <idblock.bin> [--boot-flag 0|1|2] [--snor HEX32]
"""

import hashlib
import sys

HDR_HASH_OFF = 0x600          # size_and_nimage 低 16 位 = 0x180，×4 = 0x600
HDR_COVER_LEN = 0x600         # 哈希覆盖 0x0..0x600
BOOT_FLAG_OFF = 0x0C
SNOR_OFF = 0x30

# 实测抓到的块：0x30 起 32 字节（有效内容 0x30..0x47，其余 0）
SNOR_DEFAULT = bytes.fromhex(
    "534e4f52" "00000000" "0e000000" "13026b32" "20d83c09" "00000002"
    "00000000" "00000000"
)


def main(argv):
    if len(argv) < 2:
        print("用法: idb-fixup.py <idblock.bin> [--boot-flag N] [--snor HEX]")
        return 1

    path = argv[1]
    boot_flag = None
    snor = SNOR_DEFAULT

    i = 2
    while i < len(argv):
        if argv[i] == "--boot-flag":
            boot_flag = int(argv[i + 1], 0)
            i += 2
        elif argv[i] == "--snor":
            snor = bytes.fromhex(argv[i + 1])
            i += 2
        else:
            print("未知参数: %s" % argv[i])
            return 1

    buf = bytearray(open(path, "rb").read())
    if bytes(buf[:4]) != b"RKNS":
        print("%s 不是 RKNS(v2) 头，跳过修正" % path)
        return 0
    if len(buf) < HDR_HASH_OFF + 32:
        print("%s 太小，跳过修正" % path)
        return 0

    buf[SNOR_OFF:SNOR_OFF + len(snor)] = snor
    if boot_flag is not None:
        buf[BOOT_FLAG_OFF] = boot_flag & 0xF

    buf[HDR_HASH_OFF:HDR_HASH_OFF + 32] = hashlib.sha256(
        bytes(buf[:HDR_COVER_LEN])).digest()

    open(path, "wb").write(buf)

    calc = hashlib.sha256(bytes(buf[:HDR_COVER_LEN])).hexdigest()
    stored = bytes(buf[HDR_HASH_OFF:HDR_HASH_OFF + 32]).hex()
    ok = calc == stored
    print("   SNOR 块 @0x%x: %s" % (SNOR_OFF, snor[:20].hex()))
    print("   boot_flag(哈希类型): %d" % buf[BOOT_FLAG_OFF])
    print("   头哈希 %s" % ("一致 " + calc[:16] + "…" if ok else "不一致!"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
