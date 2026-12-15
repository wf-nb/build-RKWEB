# rk3568/nsy-g68-plus —— 农商云 NSY-G68-Plus

RK3568 / 4GB DDR / **32MB SPI NOR 启动（无 eMMC、无 SD）** / M.2 / USB3.0 / 5 个千兆口（RTL8367S）/ 无 HDMI。
原厂就是 SPI NOR 那一批；后期有些批次把引导介质改成了 eMMC —— 那是另一种布局，
本目录按 **NOR 启动**做，eMMC 版不能直接用这份产物（见文末“已知限制”）。

dts 来源：`ophub/amlogic-s9xxx-openwrt` issue #845 里给出的
`zhoufuli/immortalwrt-rk356x` 那份 `rk3568-nsy-g68-plus.dts`（内核视图），外加同仓库
`package/boot/uboot-rockchip` 下的 U-Boot 版（用来核对 RGMII 延时和复位极性）。
本目录里是内核版原文，只改了文件头列出的四处。

```sh
./build.sh rk3568/nsy-g68-plus          # -> out/nsy-g68-plus-rkweb-32m.img / -uboot.img
./build.sh -l                           # 列表里应该是 "rk3568/nsy-g68-plus"
```

## 启动链和 NOR 里的布局

```
BootROM ──SFC 偏移 0x0──▶ idblock（DDR 初始化 + SPL，233472 B）
                              └─SPL 从 NOR 0x80000 读──▶ u-boot FIT（4MB）
                                                              └─ rkweb 起 HTTP :80
```

| 偏移 | 内容 | 谁认这个偏移 |
|---|---|---|
| `0x000000` | idblock（`RKNS` 头，ddr bin + 本树 SPL） | RK3568 BootROM（主线写法） |
| `0x008000` | idblock **第二份**（同一份内容） | 万一 BootROM 按 MMC 那套 LBA64 读，也有东西可跑 |
| `0x080000` | `u-boot.img`（FIT，4MB 补齐） | SPL，`CONFIG_SYS_SPI_U_BOOT_OFFS` |
| `0xf00000` | env（64KB，4KB 扇区） | U-Boot，`CONFIG_ENV_OFFSET` |

idblock 233472 B（0x39000），两份结束在 `0x41000`，离 FIT 起点还有 0x3F000。
两份是为了消掉一个上板才知道的未知数：SPI NOR 的 idblock 偏移主线是 `0x0`，
但有板子按 MMC 的 `0x8000` 走。多放一份只花 228KB，省一轮短接上电。

**为什么不是只有 `0x8000`**：eMMC/SD 上 BootROM 读 LBA64 = `0x8000`（前面留给 GPT），
SPI NOR 没有 LBA 概念，主线是从 0 开始读。所以 `board.conf` 里 `IDB_OFF=0x0`、
`IDB_OFF2=0x8000`、`FIT_OFF=0x80000`，拼包 py 直接用这三个值。

## 这块板和 DC-A588 不一样的四个地方

### 1. 千兆口是哑交换机，U-Boot 只用 gmac0

五个口全在 RTL8367S 后面，芯片的两个扩展口分别接 SoC 的 gmac0（RGMII）和 gmac1（SGMII）。
SoC 侧没有 PHY，dts 里 gmac0 是 `fixed-link { speed = <1000>; }`，靠 `CONFIG_PHY_FIXED`
把链路当成永远 up。

- 交换机不需要 U-Boot 配 VLAN，出复位就是“一口进全口出”的哑交换机；
- 但 `gmac1` 要 XPCS，U-Boot 2025.04 没有这一段，dts 里整段注释掉了。少一条 SGMII 上联
  对刷机没影响（两个 MAC 同时接同一个交换机反而会环路）。

### 2. pcie 必须拆 lane

M.2 走 PCIe 3.0，两条控制器各 1 lane（`pcie3x1` + `pcie3x2`），phy 要 1+1 拆分。
U-Boot 的 `pcie_dw_rockchip` 只认控制器上的 `rockchip,bifurcation` 布尔量，不看
`data-lanes`；不标这个，phy 还按 2+1 走，两条链路都训不起来 —— 也就是原厂 dts 注释里
“开了就挂死”的现象，跟 Kwiboo 那版补丁是同一件事。

`-over.dtsi` 里给两个控制器都标了；`pcie2x1`（`combphy2`）照原厂保留。

### 3. 没有 eMMC 也没有 SD：`self` / `protect` 都不要

`sdhci` 和 `sdmmc0/2` 全部 disabled，唯一板载介质是 SPI NOR。于是：

- **不写 `self`**：`self` 的语义是“U-Boot 自己住的那块 blk 设备”，保护区只在对 self 写入时
  生效（`rkweb_write.c: rkweb_job_on_self()`）。SPI NOR 不是 blk 设备、网页刷机也写不到它，
  所以 self 留空最安全 —— 留成 `mmc0` 只是多一行 “not present” 日志；**千万不能填 `nvme0`**，
  那样 `protect` 会把 NVMe 前 16MB 锁死，正常系统镜像根本写不进去。
- **不写 `protect`**：理由同上。
- `targets = "nvme0", "usb0"`：网页上只出现 M.2 和 USB3 口。

### 4. 没有显示

`vop` / `vop_mmu` 在 `-over.dtsi` 里关掉，`rkweb_fb_init()` 会打印
`no video device` 然后跳过 —— 刷机进度只看串口和网页。

## 交换机复位脚为什么用 gpio-hog

原厂 dts 把 RTL8367S 的复位挂在 `gmac0` 的 `snps,reset-gpio`（GPIO1_B0，低有效）上。
U-Boot 的 `dwc_eth_qos` 不认这个属性，它只认 `phy-reset-gpios`，而且那条路是给真 PHY 用的：
`gpio_request_by_name(..., GPIOD_IS_OUT | GPIOD_IS_OUT_ACTIVE)` 一上来就按“有效电平”把脚
拉低，之后只有 Tegra 的 `start_resets` 会放开 —— 拿它驱动交换机等于把芯片一直按在复位里。

所以改成 `gpio-hog`：gpio1 绑定时按 `GPIO_ACTIVE_HIGH` + `output-high` 把脚拉高（= 出复位），
同时给 `gmac0` 加了一个 `gmac0_rst` pinctrl 组，probe 时把脚再固定成 GPIO 功能。
如果哪天发现网口全不通、PHY 侧一点反应没有，先量这个脚：它应该是 3.3V。

## 已知不确定项（上板先验这几个）

| 项 | 现在的值 | 不对时的现象 | 怎么改 |
|---|---|---|---|
| NOR 容量 | **32MB**（实测），env 落在 `0xf00000`，只占前半片 | `sf probe` 报的容量不是 32MB | 若换成 16MB 的片子：env 正好在边界内，仍可用；整包改成 `FULL_SIZE=16777216` 重出 |
| RGMII 延时 | `tx_delay = 0x3f` / `rx_delay = 0x2c`（内核值） | 链路 up 但 DHCP 一直超时、丢包 | 换回原厂 U-Boot 的 `0x3c` / `0x2f`（`&gmac0` 里有注释） |
| 交换机复位极性 | 高 = 出复位 | 五个口都不通 | 改 `-over.dtsi` 里 hog 的 `output-high` → `output-low` |
| M.2 在哪条控制器上 | `pcie3x1` + `pcie3x2` 都开 | 网页只看到 usb0、没 nvme0 | 抓串口看 `rkweb: pcie ... probe`，把没插卡的那条 `status = "disabled"` |

## 和内核 dts 的差异

四处，都在文件里有注释：

1. `gmac1`（SGMII + XPCS）整段注释；
2. `vcc5v0-host` / `vcc5v0-otg` 两个 regulator 的**节点名**去掉 `-regulator` 后缀 ——
   rkweb 重新扫盘前会按固定路径把 USB VBUS 再打开一次，路径要对得上（`regulator-name` 没动）；
3. `flash@0` 的 `compatible` 从 `"spi-nor"` 改成 `"jedec,spi-nor"` —— U-Boot 的 spi-nor 只认
   后者（`lib/fdtdec.c: COMPAT(GENERIC_SPI_FLASH, "jedec,spi-nor")`），内核两种都收；
4. `tx_delay` / `rx_delay` 上方加了一段取值说明。

## U-Boot 树里为此改的公共代码

八处，都在树里（`work/uboot-bsp-v5`）：

| 文件 | 改动 |
|---|---|
| `include/configs/rkdev-rk3568.h`（新增） | 板级配置头，include `rk3568_common.h`，`SYS_BOARD` 仍是 `rkdev`；补 `CONFIG_ROCKUSB_G_DNL_PID` |
| `board/rockchip/rkdev/Kconfig.rk3568`（新增） | `RKWEB_RK3568` 开关 + 由它带出 `SYS_BOARD="rkdev"` / `SYS_CONFIG_NAME="rkdev-rk3568"` |
| `arch/arm/mach-rockchip/rk3568/Kconfig` | 在 `evb_rk3568` 那行**之前** source 上面这个文件 |
| `arch/arm/mach-rockchip/spl.c` | `spl_boot_device()` 原来硬编码 `BOOT_DEVICE_MMC1`；加了 `CONFIG_IS_ENABLED(SPI_LOAD)` 分支返回 `BOOT_DEVICE_SPI` |
| `board/rockchip/rkdev/rkweb_target.c` | PCIe compatible 改成表（rk3568/rk3576/rk3588），表本身用 `CONFIG_IS_ENABLED(PCI)` 包住；`rkweb_ram_mb()` 里 RK3588 专用寄存器读加 `#if ROCKCHIP_RK3588` |
| `board/rockchip/rkdev/rkweb_fb.c` | 关掉 DRM 时给 `rockchip_show_bmp()` 一个空实现，否则链接缺符号 |
| `drivers/misc/rockchip-io-domain.c` | 去掉 `#include <asm/arch/clock.h>`（RK3568 没这个头，驱动里也没用到 clock API） |
| `boot/image-fit.c` | `calculate_hash()` 的 `defined(CONFIG_DM_HASH)` 改成 `CONFIG_IS_ENABLED(DM_HASH)`，让 SPL 走 `lib/hash` 那条路 |

前三条是为了让 `SYS_BOARD` 落到 `rkdev`。为什么不在 defconfig 里直接写
`CONFIG_SYS_BOARD="rkdev"`：`SYS_BOARD` / `SYS_CONFIG_NAME` 是没有 prompt 的符号，
defconfig 里写了也会被 syncconfig 按默认值重算覆盖，最后拿到 `evb_rk3568`，make 会去找
`board/rockchip/evb_rk3568/evb_rk3562.o`（真编过一次，就挂在这）。

顺序也有讲究：同一符号多条 `default` 时 Kconfig 取第一条条件成立的，所以
`Kconfig.rk3568` 必须排在 `evb_rk3568` 之前；开关关着的时候它那几条条件不成立，
其它 RK3568 板子仍拿到 `evb_rk3568` 的默认值，行为不变。

`spl_boot_device()` 那条只对 `CONFIG_SPL_SPI_LOAD=y` 的构建生效，其它板子（MMC 启动）
走原路，行为不变。

## 编译实测（2026-12-12，WSL Ubuntu 22.04 + gcc-arm-10.3-2021.07）

```sh
./build.sh rk3568/nsy-g68-plus
```

产物（`out/`）：

| 文件 | 大小 | sha256 |
|---|---|---|
| `nsy-g68-plus-rkweb-16m.img` | 16777216 | `9bfc85cec852930c33ef20213d95b73a9553a165dc481f389341385e42cd323b` |
| `nsy-g68-plus-uboot.img` | 4194304 | `614dd0067d992b31fbf976118d914296bbec61b31d0187509cd4178faac0c482` |
| `idblock.bin`（`-T rkspi`） | 466944 | 见 `out/`，每次编译随 SPL 变化 |

`wsl/verify.sh` 编后自动核对，全部通过：

- FIT 里 `u-boot`（gzip，578 KB，载入 `0x00200000`）+ `fdt`（101 KB）；
- 16MiB 整包：`0x0` 是 `524b4e53`（`RKNS`），idblock 稀疏到 `0x72000`，
  `0x800000` 是 `d00dfeed`（FIT），末尾到 16MB 全 0；
- `idblock.bin` 的 rkspi 摊开特征：`0x800` 全 0、`0x2000` 有数据（每个 4KB 只用前 2KB）；
- `spl/u-boot-spl.dtb` 里有 `spi@fe300000` 和 `flash@0`（`jedec,spi-nor`），
  `spl/u-boot-spl` 里 `_u_boot_list_2_spl_image_loader_2_BOOT_DEVICE_SPI` 指向
  `spl_spi_load_image`，`spi_flash_probe` / `spi_nor_scan` 都链进来了；
- SPL 171390 B / 上限 262144 B（早期 malloc 池 `0x18000` 不占 .bin 体积）；
- DTB：`model = "NSY-G68 AX3000 Router"`、`compatible` 含 `nsy,g68-plus`、
  `rkdev,web` 节点 `targets = "nvme0 usb0"`、无 `self` / 无 `protect`、
  `sdhci` disabled、`gmac0` okay（带 `fixed-link`）、`pcie3x1/x2` 带 `rockchip,bifurcation`。

## 编译过程中真踩到的坑（都已修在这里）

1. `SYS_BOARD` 退化成 `evb_rk3568` → `No rule to make target 'board/rockchip/evb_rk3568/evb_rk3562.o'`。
2. `CONFIG_ROCKUSB_G_DNL_PID` 未定义 —— `rk3568_common.h` 没这条（`rk3588_common.h` 里有），
   `f_rockusb.c` 直接把它当常量用。
3. `drivers/misc/rockchip-io-domain.c` 引 `asm/arch/clock.h`，RK3568 的 asm/arch 下没有这个头。
4. RK3588 版 rockchip DRM 在 RK3568 上 `np_to_ofnode` 的 const 限定符直接 `-Werror` 失败；
   这块板没有显示，索性把 `DRM_ROCKCHIP` 关掉。
5. SPL 链接缺 `sysreset_walk` / `reset_cpu`（defconfig 里少了 `CONFIG_SYSRESET=y`，
   只有 `SYSRESET_PSCI` 时 Kconfig 会把它关掉）。
6. SPL 链接缺 `hash_algo_lookup_by_name` 等 —— SPL 不编 `drivers/crypto/hash`，
   但 `image-fit.c` 里 `defined(CONFIG_DM_HASH)` 在 SPL 也成立。
7. **SPL 只认 MMC**：`spl_boot_device()` 在这套 BSP 里硬编码 `BOOT_DEVICE_MMC1`，
   NOR 板会去摸不存在的 MMC。必须加 `SPI_LOAD → BOOT_DEVICE_SPI` 分支，
   否则 `spl_spi_load_image()` 永远不会被调用（编出来了但运行期走不到）。
8. **`bootph-*` 在 `u-boot.dtb` 里看不到是正常的**：U-Boot 构建时用 `fdtgrep` 把
   `bootph-*` 从最终 DTB 里剥掉（`scripts/Makefile.lib`），SPL 用的是另外生成的
   `spl/u-boot-spl.dtb`（`-b bootph-all -b bootph-pre-ram`）。要确认 SPL 能不能 bind SFC，
   得看 `spl/u-boot-spl.dtb`，看 `u-boot.dtb` 会误判成“没生效”。
9. **`compatible = "spi-nor"` 在 U-Boot 里绑不上**，必须 `jedec,spi-nor`（见“和内核 dts 的差异”第 3 条）。
10. **env 原来在 MMC 上**：`CONFIG_ENV_IS_IN_MMC` + `0x3f0000` 在 NOR 板上没有介质可写，
    网页里改的 `rkweb_*` 设置存不住。改成 `ENV_IS_IN_SPI_FLASH` + `0xf00000`。
11. **加了 SPI NOR 之后 SPL 早期 malloc 不够**（上板实测，第一次刷进去就挂在这）：

    ```
    U-Boot SPL board init
    alloc space exhausted ptr a000 limit 8000
    spl_early_init() failed: -12
    ### ERROR ### Please RESET the board ###
    ```

    默认 `CONFIG_SPL_SYS_MALLOC_F_LEN=0x8000`（32KB），SPI NOR + SFDP + SFC 这套在
    `spl_early_init()` 阶段就把 DM 树和 flash 描述符吃穿了。改成 `0x18000`。
    这个池子在 BSS 里，不进 `.bin`，所以 SPL 文件大小没变（171390 B），
    但**别拿“体积没涨”当没生效** —— 要 `grep CONFIG_SPL_SYS_MALLOC_F_LEN .config` 确认。
12. **`idblock.bin` 不是 Loader**：拿它去 RKDevTool 的「下载Boot」会弹
    `创建IMAGE对象失败,停止执行!`。idblock 是 `mkimage -T rksd` 的介质镜像（ddr+spl 裸拼），
    Loader 是 `boot_merger` 按 `RK3568MINIALL.ini` 打的（带 Rockchip 那头信息），
    本树编出来叫 `rk356x_loader_v1.26.114.bin`。刷机时「下载Boot」用后者。
13. **SPI NOR 上照样用 `-T rksd`（平铺），不要用 `-T rkspi`**。
    `tools/rkspi.c` 那句“每个 4KB 只用前 2KB”是 rk3288 那代 BootROM 的怪癖；
    RK3568 用的是 RKNS(v2) 头，里头都是绝对扇区偏移，BootROM 在 NOR 上按线性读。
    实测（同一份 SPL、同一套擦除+写入，导出镜像逐字节校验过）：
    - `rkspi`（摊开、466944 B）→ BootROM 一声不吭，直接 MaskROM；
    - `rksd`（平铺、233472 B）→ **DDR 初始化 + U-Boot SPL 立刻跑起来**。
    所以 `board.conf` 里是 `IDB_TYPE="rksd"`，临时对照可用
    `ENV_IDB_TYPE=rkspi ./build.sh ... --tag x` 覆盖。
15. **SFC 必须有 `spi0` 别名**，否则 SPL 起得来但读不到 NOR：

    ```
    sfc cmd=6bH(6BH-x4)          ← 驱动 bind/probe 都正常
    Trying to boot from SPI
    Invalid bus 0 (err=-19)      ← 按 seq 0 找不到控制器
    SPI probe failed.  Error: -19
    SPL: failed to boot from all boot devices
    ```

    `spl_spi_load_image()` 用 `spi_flash_probe_bus_cs(CONFIG_SF_DEFAULT_BUS=0, 0, …)`
    走 `uclass_get_device_by_seq(UCLASS_SPI, 0)`，而 DM 的 seq 只从 `aliases`
    里取；dts 没写 `spi0 = &sfc` 时它的 seq 是 -1，按 0 号查就是 `Invalid bus 0`。
    `-over.dtsi` 里已补。注意 `bootph-*` 会被 fdtgrep 从 `u-boot.dtb` 剥掉，
    验证要看 `spl/u-boot-spl.dtb`。
16. **`SCLK_SFC` 没有低于 24MHz 的档位，SPI NOR 探测却会先要 1MHz**：

    ```
    rockchip_sfc spi@fe300000: set_freq=1000000Hz fail, check if it's the cru support level
    rockchip_sfc spi@fe300000: Cannot set speed (err=-2)
    SPI probe failed.  Error: -19
    ```

    `spi_nor_scan()` 走 `spi_set_speed_filter_dev(dev, 1000000)` 先把总线降到
    1MHz 再读 ID，而 `rk3568_sfc_set_clk()` 只有 24/50/75/100/125/150MHz 六档，
    低于 24MHz 直接 `return -ENOENT`，于是整条启动链死在“找不到 flash”上。
    改法（`drivers/clk/rockchip/clk_rk3568.c`）：低于 `OSC_HZ` 的请求一律压到
    `SCLK_SFC_SEL_24M`，按“取最接近的支持频率”语义处理，不再返回错误。
17. **`CONFIG_SPL_MISC_DECOMPRESS` 会把 gzip 解压甩给 Rockchip 硬件解压器，返回 -ENODEV**：

    ```
    Trying fit image at 0x800000 sector
    ## Checking u-boot 0x00200000 (gzip @0x00c00800) ... sha256(3d434fd3b2...)
    + u-boot: decompress error, ret=-19
    ```

    `arch/arm/mach-rockchip/fit_misc.c:fit_decomp_image()` 里，只要
    `CONFIG_IS_ENABLED(MISC_DECOMPRESS)` 成立就走
    `misc_decompress_process(..., DECOM_GZIP, ...)`（SoC 内置解压 IP），
    `CONFIG_SPL_GZIP` 的软件 `gunzip()` 根本轮不到。-19 就是它返回的 `-ENODEV`。
    这块板/这颗 SoC 上硬件解压不可用，所以在 defconfig 里
    `# CONFIG_SPL_MISC_DECOMPRESS is not set`（连带 `SPL_ROCKCHIP_HW_DECOMPRESS`），
    让它回落到 `gunzip()`。代价：SPL 从 171390 B 涨到 180863 B，仍远小于
    `SPL_MAX_SIZE=0x40000`。
14. **瑞芯微工具会在写完 IDB 后往头里压一个 `SNOR` 块，把 IDB 头哈希弄坏**。
    实测：擦除到全 `FF` 之后写 16MB 包，导出镜像和源文件逐字节比对，
    **只有 `0x30..0x47` 这 20 字节不同**，全是工具塞进去的
    `53 4E 4F 52 00 … 0e 00 00 00 13 02 6b 32 20 d8 3c 09 00 00 00 02`。
    这块正好落在头哈希的覆盖范围 `0x0..0x600` 内，而 mkimage 存的 SHA256
    是按原始内容算的，于是必然对不上：

    ```
    sha256(NOR[0:0x600]) = 73471ced…   ≠   NOR[0x600:0x620] = b9358f52…
    ```

    BootROM 读 IDB 第一步就是校验这个哈希，不匹配 → 判无效 IDB → MaskROM，
    串口一个字都不出（连 DDR banner 都没有，别去怀疑 DDR 参数）。
    修法：`idb-fixup.py` 把该块按实测值预先填好、再重算头哈希，
    由 `build.sh` 在 `mkimage` 之后自动调用；写进去后工具再压一次是同样的值，
    等于空操作，头哈希就自洽了。备用方案是 `IDB_BOOT_FLAG=0`（哈希类型改成
    0，不做校验），对应产物 `nsy-g68-plus-rkweb-16m-nohash.img`。

18. **U-Boot 主程序里的 ARMv8 Crypto Extension 在这颗片上直接 `Synchronous Abort`**
    （2026-12-13 实测，这是打通启动链之后的第一个主程序崩溃）：

    ```
    [Vendor ERROR]:Invalid boot device type(0)
    "Synchronous Abort" handler, esr 0x02000000
    PC = 0x20224c   LR = 0x2aa5c8   ESR_EL3 = 0x02000000
    ```

    符号化后栈是
    `board_late_init → rockchip_setup_macaddr → hash_block → sha256_csum_wd
    → sha256_update → sha256_armv8_ce_process+0x3c`。反汇编那条地址就是故障指令：

    ```
    20224c:  5e282a30   sha256su0  v16.4s, v17.4s
    202258:  5e164338   sha256h    q24, q25, v22.4s
    ```

    `esr 0x02000000`（EC=0 / IL=1，未知原因）就是这条 CE 指令取下不来的结果。
    日志里那句 `Best Crypto: hash_sw_ce, mod_exp_sw` 是
    `drivers/crypto/hash/hash_sw.c` 在 `CONFIG_ARMV8_CE_SHA256`
    存在时把软件实现标成 `hash_sw_ce` 并给 `CRYPTO_PRIORITY_BEST`，
    于是 `rockchip_setup_macaddr()` 算 OTP MAC 的哈希时被选中的正是 CE 版。
    修法：defconfig 里整组关掉（SPL 侧本来就是关的，所以 SPL 的 FIT 校验一直正常）：

    ```
    # CONFIG_ARMV8_CRYPTO is not set
    # CONFIG_ARMV8_CE_SHA1 is not set
    # CONFIG_ARMV8_CE_SHA256 is not set
    # CONFIG_SPL_ARMV8_CE_SHA1 is not set
    # CONFIG_SPL_ARMV8_CE_SHA256 is not set
    ```

    验证判据：`grep -c sha256_armv8_ce System.map` 必须是 0，
    `objdump -d u-boot | grep -E 'sha256su|sha256h|sha1c|aese'` 也必须为空。
    （顺带一句：`esr` 这类异常先算地址、再 objdump 看指令，比猜配置快得多。）

19. **`EQOS_DMA_MODE_SWR stuck`：GMAC 的 DMA 时钟域一直没跑起来**
    （2026-12-13 实测，主程序跑通后的第二个卡点）：

    ```
    rkweb 5.2: U-Boot web flasher
    rkweb: DHCP request 1/5 ...
    EQOS_DMA_MODE_SWR stuck
    FAILED: -110
    Could not start ethernet@fe2a0000
    ```

    RK3568 的 gmac 走 `dwc_eth_qos.c` + `dwc_eth_qos_rockchip.c`
    （`CONFIG_DWC_ETH_QOS_ROCKCHIP=y`，`ETH_DESIGNWARE` 关着）。
    `dwc_eth_qos.c` 里 `eqos_start()` 的顺序是 `start_resets` → 写
    `DMA_MODE.SWR` → `wait_for_bit_le32`（`swr_wait = 10us`）。
    SWR 自清不掉，就只有一种解释：DMA/MTL 的时钟域没在跑。

    这台板子上已经被实测**排除**的假设（别再重复尝试）：

    - **时钟门没开** —— 盲写 36 组 `clkgate_con` 为 `0xffff0000` 无效；
      单打 `CLKGATE_CON(15)=0x33C` 的 bit4/5/6/7/8/12 也无效。
      而且这组寄存器**读回恒为 0**（它只是写掩码寄存器，不带状态回读），
      所以「读回 0」既不能证明门关也不能证明门开。
    - **复位位映射错** —— `softrst_con[13]=0x434` 的 bit7 就是
      `SRST_A_GMAC0`(215)：写 `(0xffff0000 | BIT(7))` 后
      `MAC_VER` 立刻从 `0x00003051` 变 `0x00000000`，放开又恢复，
      说明映射完全正确，复位也确实生效。
    - **复位没做干净** —— 整块 assert→deassert 之后再读，
      `MODE` 仍是 `0x00000001`、`SYSBUS_MODE=0x01010000`、
      `CH0_CTL=0x00000000`（能读到合法值，说明 DMA 寄存器块可访问）。
    - **APB 侧没时钟** —— `MAC_VER` @ `0xfe2a0110` 读得出真值 `0x00003051`。

    2026-12-13 那轮日志的直接判据（`MODE=0x00030001` 是写 0 之前的状态）：

    ```
    g68: GATE15(before)=0x00000000 VER=0x00003051 MODE=0x00030001
    g68: GATE15(after )=0x00000000 VER=0x00003051 MODE=0x00030001
    g68: SWR retry    -> MODE=0x00000001 SYSBUS=0x01010000 CH0CTL=0x00000000
    EQOS_DMA_MODE_SWR stuck
    ```

    `MODE` 能被写掉（`0x00030001` → `0x00000001`），说明寄存器写通路是通的，
    但 **bit0（SWR）无论如何都为 1**，这就是缺时钟的典型特征。

    最后一层可疑点，按 Linux `drivers/clk/rockchip/clk-rk3568.c` 定位：
    `SCLK_GMAC0` 的父 mux 是 `mux_gmac0_p = {clk_mac0_2top, gmac0_clkin}`，
    `clk_mac0_2top = {cpll_125m, cpll_50m, cpll_25m, ppll}`，
    `clk_gmac0_rgmii_speed = {clk_gmac0, clk_gmac0, tx_div50, tx_div5}`，
    `SCLK_GMAC0_RX_TX = {rgmii_speed, rmii_speed, xpcs_mii}`，
    全部落在 `CLKSEL_CON(31)=0x17C`：bit[1:0] rx_tx、bit2 gmac0、
    bit[5:4] rgmii_speed、bit[9:8] mac0_2top。
    板级 dts 的 `assigned-clock-parents` 原先只给了 `SCLK_GMAC0_RX_TX` 一个父时钟，
    `SCLK_GMAC0` 自己的 mux 就停在上电/BootROM 留下的 `gmac0_clkin`
    （外部 125M 输入），而本板没有这个输入 → TX 时钟没有源。
    修法见第 21 条。

20. **gmac0 是 RGMII 直连 RTL8367S 的扩展口，交换机本身不经 U-Boot 配置**：
    板级 dts 里 `rtlgsw@0 { compatible = "realtek,rtl8367s"; cpu_port = <7>;
    realtek,extif2 = <0 0 1 ...>; }`（`extif2` 就是 RGMII），内核侧由
    `rtl8367s` 那个 PHY/switch 驱动通过 `mdio0` 配好扩展口和 VLAN。
    U-Boot 里没有这个驱动，所以 `&gmac0` 用 `fixed-link 1000M` 直接发车，
    前提是 RTL8367S 复位后默认就把 EXT 口当 RGMII 用。如果时钟修好、
    SWR 不再报错但 DHCP 还是拿不到地址，下一步就是给 RTL8367S 写最小初始化
    （`snps,reset-gpio = <&gpio1 RK_PB0>` 是它的复位脚）。

21. **修法：dts 补齐 `SCLK_GMAC0` 父时钟 + 驱动里直接强制 mux 到内部 `cpll_125m`**
    （对应第 19 条最后一层可疑点）：

    1. 板级 dts（`files/dts/upstream/src/arm64/rockchip/rk3568-nsy-g68-plus.dts`）：

       ```dts
       assigned-clocks        = <&cru SCLK_GMAC0_RX_TX &cru SCLK_GMAC0>;
       assigned-clock-parents = <&cru SCLK_GMAC0_RGMII_SPEED &cru CLK_MAC0_2TOP>;
       assigned-clock-rates   = <0 125000000>;
       ```

       （`CLK_MAC0_2TOP` = 182 = `0xb6`，`SCLK_GMAC0_RGMII_SPEED` = 387 = `0x183`。）

    2. 驱动（`eqos_start_resets_rk()`）里在写 SWR 之前直接压寄存器，
       绕开 clk 框架（这棵树没有 `.enable`，且 `get_rate` 对 gmac 的
       好几个 ID 返回 `-ENOENT`，不可靠）：

       ```c
       writel(((0x7u << 8) << 16) | 0, cru + 0x338);   /* aclk/hclk/pclk_php，con14 bit8/9/10 */
       writel((0x1F30u << 16) | 0,     cru + 0x33C);   /* gmac0 六个门，con15 */
       readl(cru + 0x178) & ~0x3u  -> 写回               /* aclk_php sel = gpll300 */
       sel31 = readl(cru + 0x17C);
       writel(sel31 & ~((3<<8)|(1<<2)|(3<<4)|3), cru + 0x17C);  /* 全压到 cpll_125m */
       ```

       判据：新日志第一行会打出
       `SEL30=0x… SEL31=0x… CPLL…/… VER=0x00003051 MODE=0x…`。
       `SEL31` 清零后再看 `SWR retry -> MODE=0x…`：bit0 变 0 就说明这条路打通了。
       `CPLL` 那一对是 `0x60/0x64`（`PLL_CON(24)`），第二个数 **bit31=1 表示 CPLL 已锁定**
       （`rk3568_clk_init` 里会把 CPLL 拉到 `CPLL_HZ = 1000MHz`）。

22. **`EQOS_DMA_MODE_SWR` 的最终解：先让 RTL8367S 把 125M RXC 送出来**
    （2026-12-13，接着第 19/21 条，这是真正打通 SWR 的一步）

    第 19、21 条把 SoC 侧查穿了：复位映射对、CRU 门控复位值就是开、`CPLL` 锁在
    1000MHz、`CLKSEL_CON(31)` 四个 mux 都在 `cpll_125m`，而 `MAC_VER=0x3051`、
    MDIO 的 `GB` 位能自清 —— 说明 GMAC 的应用时钟一直在跑。SWR 仍清不掉的
    唯一解释就在板子外面：WAN 走 RTL8367S 的 EXT2(RGMII) 扩展口，RGMII 下
    125M 接收时钟由交换机提供，**DMA 软复位要等这个外部时钟**。

    实测判据（第 19 条那版日志）：`mdio pa=0 GB=0 data=0xffff` = 时钟域活着
    但对端没应答，因为交换机不在 0 号地址。

    做法：在 `eqos_start_resets_rk()` 里、DMA 软复位之前，用 EQOS 的 MDIO
    （`MAC_MDIO_ADDRESS @0x200`，`PA[25:21]/RDA[20:16]/CR[11:8]/GOC[3:2]/GB[0]`，
    `CR=5` 对应 250~300MHz 的 `aclk_gmac0`）直接走**Realtek SMI 协议**配交换机：

    ```
    写: mdio_wr(29,31,0x0E) -> (29,23,reg) -> (29,24,val) -> (29,21,0x03)
    读: mdio_wr(29,31,0x0E) -> (29,23,reg) -> (29,21,0x01) -> mdio_rd(29,25)
    ```

    MDIO 地址 29 来自板级 dts 的 `realtek,id = <29>`。EXT2 寄存器（`rtl8365mb.c`）：

    | 寄存器 | 含义 | 写值 |
    |---|---|---|
    | `0x13C3` | DIGITAL_INTERFACE_SELECT，bit[3:0] 口模式 | `(旧 & ~0xF) \| 1` = RGMII |
    | `0x13C5` | EXT_RGMXF，b[2:0] RXdelay / b3 TXdelay | `0` |
    | `0x13C4` | DIGITAL_INTERFACE_FORCE | `0x1076` = EN\|TXPAUSE\|RXPAUSE\|LINK\|DUPLEX\|1000M |

    配完 `udelay(20000)` 再重试 SWR，日志立刻变成：

    ```
    g68: ext2 sel 0000->0001 force 1076 rgmxf 0004
    g68: SWR retry    -> MODE=0x00000000 VER=0x00003051
    ```

    `MODE` 的 bit0 归零 = DMA 软复位完成。（顺带记一笔：`0x1300` CHIP_ID 读回
    `0x0000`、`0x1301` 读回 `0x00a0`，ID 可疑但寄存器读写通路是通的，
    `ext2 sel 0000->0001` 的写回已经证明了。）

23. **fixed-link 假 PHY 的 `Synchronous Abort`：`phy->node` 被覆盖成 ofnode_null**
    （2026-12-13，接第 22 条，SWR 一通过就暴露出来）

    现象：`SWR retry -> MODE=0x00000000` 之后立刻 `Synchronous Abort, esr 0x96000004`
    （data abort / translation fault level 0），回溯里 `x19 = 0xaa010000d53e1000`：

    ```
    Call trace: fixedphy_config +0x7c -> ofnode_read_u32_default
                -> of_read_u32_index -> of_find_property_value_of_size
                -> of_find_property +0x18
    ```

    根因在 `drivers/net/dwc_eth_qos.c:eqos_start()`：

    ```c
    eqos->phy->node = eqos->phy_of_node;   /* 无条件覆盖 */
    ```

    `fixed_phy_create()` 造出来的假 PHY `phydev->dev == NULL`，`phydev->node` 已经
    指向 `fixed-link` 子节点；这行把它覆盖成 `eqos->phy_of_node`。本板没有
    `phy-handle`，`phy_of_node` 是 `ofnode_null()`，于是 `phy_get_ofnode()`
    退回 `dev_ofnode(NULL)` 读到不可映射地址。

    修法（两行）：

    ```c
    if (ofnode_valid(eqos->phy_of_node))
            eqos->phy->node = eqos->phy_of_node;
    ```

## 刷写（只有 SPI NOR，没有 eMMC）

PC 端 `RKDevTool` / `rkdeveloptool`，**存储切到 SPINOR**：

1. 短接点短接后上电进 MaskROM。NOR 板没有 blk 设备，`rockusb 0 mmc 0` 那条路用不了，
   只能走 MaskROM；
2. 「高级功能 → 下载Boot」选 **`rk356x_loader_v1.26.114.bin`**（本仓库编出来的 Loader，
   481728 B），或者板子自带的 `rk356x_spl_loader_v1.21.113.bin`；
3. 「下载镜像」勾 **强制按地址写**，地址 `0x00000000`，文件 `nsy-g68-plus-rkweb-16m.img`，执行；
4. 或者只换引导：地址 `0x00800000`，文件 `nsy-g68-plus-uboot.img`（4MB）。

**`idblock.bin` 不能拿去「下载Boot」**：它是 `mkimage -T rksd` 出来的“写到介质上”的镜像
（ddr bin + spl 直接拼接），没有 Rockchip Loader 那层头信息，RKDevTool 会在
「创建IMAGE对象失败,停止执行!」这里直接拒绝。Loader 是另一个东西，由 `make.sh` 用
`boot_merger` 按 `RK3568MINIALL.ini` 打包（就是上面那个 `rk356x_loader_v1.26.114.bin`）。
两者作用也不同：Loader 只负责把 DDR 跑起来、给 PC 端提供读写存储的能力；
idblock 才是刷进 NOR 里、开机时 BootROM 要读的那份。

`rkdeveloptool` 等价：`db rk356x_loader_v1.26.114.bin` → `wl 0 nsy-g68-plus-rkweb-16m.img`
（它按 512B 扇区算，0 就是 NOR 偏移 0；单独更新 FIT 用 `wl 0x4000 uboot.img` = `0x800000`）。

## 还没验证的

硬件行为一条都没验：NOR 实际容量、RGMII 延时、交换机复位极性、M.2 挂哪条 PCIe、
SPL 里 SFC 的时钟/DMA（`u-boot,spl-sfc-no-dma` 是 rk356x 的既有标记，理论够用）。
上面“已知不确定项”那张表就是上板时要先看的四个点。

## 已知限制

- **网页「Uboot 升级」走 spi_flash 直写，NOR 不进下拉框**：本构建没开
  `CONFIG_MTD_BLK`/`DM_MTD`/`SPI_FLASH_MTD`，`sf_probe.c` 不会建 `UCLASS_MTD` 的
  blk 设备，NOR 根本没有 `blk_desc`，`blk_dwrite` 那条路不存在。所以 `/api/uboot`
  直接调 `spi_flash_probe_bus_cs()` + `spi_flash_erase_dm()/write_dm()`（按芯片自报的
  擦除粒度整块擦再写），写 `0x800000` 起 4 MiB；NOR 也不进刷盘页下拉框
  （`rkweb_target_ensure_mtd()` 找不到块设备时返回 `-ENODEV`，服务端自动切直写）。
  整片重写 NOR 仍要走 RKDevTool 写 `0x0`。
- **升级到一半断电要 MaskROM 救**：直写会先把 4 MiB 槽整段擦掉，中途断电 FIT 就是坏的，
  板子起不到 web flasher，只能用 RKDevTool + `rk356x_loader_v1.26.114.bin` 重写 `0x0`。
- **按住按键默认进网页刷机**：`rkweb_key_mode` 缺省为 `web`；要 MaskROM 得显式设
  `setenv rkweb_key_mode rom`（设置页「按键模式」同）。以前缺省是 `rom`，
  按住 reset 上电会直接写 BROM 标志复位进 MaskROM，还得重新上电才能回来。
- **系统必须放 NVMe 或 USB**：32MB NOR 只用了前 5MB 放引导（idblock 0.23MB×2 + FIT 4MB + env 64KB），
  剩下的空间 rkweb 也写不进去（见上一条）。
- **eMMC 批次不适用**：那种板要 `IDB_OFF=0x8000` / `FIT_OFF=0x800000`、env 回 MMC、
  `self="mmc0"` + `protect`，别拿这份产物去刷。
- **没有 SD 卡兜底**：刷坏了只能 USB + MaskROM（短接/上电）救。
- **交换机不做管理**：全部五个口在同一个广播域，网页刷机时插哪个口都能通。
