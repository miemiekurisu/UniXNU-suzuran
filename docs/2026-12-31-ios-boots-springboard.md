# 2026-12-31 — iOS 在 sumire (Z5 Dual E6683) 上跑到 SpringBoard 锁屏

## 里程碑（已确认）

- XNU 内核启动成功：verbose 控制台可见 launchd、backboardd、securityd/accountsd/analyticsd 等
  用户态进程；`disk0s42` root 镜像被 NativeSdhci 正常读取（143s 读 + 27s 哈希）。
- 白苹果 logo 正常渲染；约 4 分钟进入锁屏；无密码（内核 AppleKeyStore 桩：no keybag, no passcode,
  unlocked；stage-ios-root.py 已将 Setup 标记完成）。
- 用户已解锁并打开 Developer Mode —— 触摸/UI 交互可用。
- 唯一 CRASH 行 `InstallCoordination ... ENOTSUP` 是参考项目已知无害项。

## 突破点：v29 = 8 核 spin-table 交接

v25–v28d 黑屏根因：loader 把 ADT 里的 `/psci spin-table-mailbox` 占位 patch 成了 mailbox 地址，
但跳过了 `quiesce_irqs()` + `start_secondaries()`，也没有把副核停进 spin table，且用 `cpus=1`。
内核 ArmCpu 走 spin-table 放核时无人轮询 → 没有定时器 → 内核在第一个 timed wait 挂死（NATLOG 全零）。

v29 相对 v28d 恢复三段（与 suzuran 验证过的 loader-v19 逐字一致）：
`quiesce_irqs()` → `start_secondaries(own_slots ? park_slots : MB_VA)` → cmdline `cpus=8 sheng-smp=1`。
`gpu_power()` 保持跳过（v28c 证明它导致 SoC 复位进 Android）。

## 当前版本

| 版本 | 差异 | 镜像 sha256 |
|---|---|---|
| v29 | 8 核交接，`lumiafb_hz=30` | `b3295184febfdde1823697f5ca28c700f938dee3bdc0f17361ced3f32c7ff389` |
| v30 | 仅 `lumiafb_hz=30 → 10`（面板拷贝降到 1/3 CPU） | `4fecaf8d15476cd8229ee4a729dd495e7f2f45edbaff72e750276293dcb803e2` |

镜像位置（Mac）：`/Volumes/game/android_tmp_build/UniXNU-suzuran/suzuran/loader-xnu-full33-sumire-vNN.img`

## 已知显示问题

- UI 卡顿：backboardd 软渲染 750×1334 画布 + NativeDisplay 每帧 CPU 缩放拷贝到 1080×1920 面板。
- 雪花闪现：`presentFitted()` 直接从 backboardd 正在绘制的 IOSurface 采样（无缓冲同步），
  抓拍到半帧时出现花屏像素。降低 `lumiafb_hz` 可减少采样次数。
- 参考项目（suzuran）本身也是软件渲染，且明确无 Wi-Fi/蓝牙/cellular/音频/相机；GPU 路线是实验性的。

## 构建配方（Mac）

```sh
export PATH=/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin
cd /Volumes/game/android_tmp_build/UniXNU-suzuran/suzuran/loader
./build-loader.sh loader-vNN-sumire Image-loader-vNN-sumire
sed "s/cmdline-v29.txt/cmdline-vNN.txt/; s/loader-xnu-full33-sumire-v29.img/loader-xnu-full33-sumire-vNN.img/g" \
    build-full33-sumire-v29.py > build-full33-sumire-vNN.py
python3 build-full33-sumire-vNN.py k-ci.macho
```

内核 `k-ci.macho` sha256 `7da96fec7d49c5a747e9d5a5a1ce1163178914c64cdc65262f3d6914336792f5`。

## 回滚保障

- boot 分区从未写入，只 `fastboot boot`。
- 原始 boot 备份：`backup/2026-12-26/partitions/z5backup/boot.img`
  （64 MiB，sha256 `69A3BB397C6D9037714AE232C658C657867EF9166EC684C039346F9613321B8E`）。
- 若未来把 loader 固化到 boot 分区：恢复命令 `fastboot flash boot boot.img`；TWRP 分区不受影响。

## 下一步

1. v30 效果对比（卡顿/雪花），选定 `lumiafb_hz` 最优值。
2. 决定是否把 loader 固化到 boot 分区（可回滚；代价是 Android 不能正常启动）。
3. 驱动补全按投入产出排序：USB 设备模式（调试控制台）> 显示优化 > GPU 路线移植（大工程）。
4. 保留 `NATLOG` 流程：TWRP 下 `adb exec-out dd` 拉取 `mmcblk0p42` 尾部 32MiB，本地
   `python repos/UniXNU-suzuran/scripts/read-natlog.py --all` 解析。
