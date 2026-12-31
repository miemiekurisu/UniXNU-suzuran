# v32：显示路径与启动时间（2027-01-01）

## v31 的结论（GPU 供电）

- `gpu_power()` 里四个 SCM/SIP 调用（`scm_call` 的 regulator/RPM 请求）全部删除后，`fastboot boot` 的镜像
  在 10 分钟窗口内**没有出现 v28c 式整机复位**（`/tmp/v31-watch.log` 27 行，`fastboot=0 adb=0`）。
- 保留的是 RPM corner + SWEN、`clk2` gfx3d 300 MHz、CX/GX GDSC、ahb/gfx3d/rbbmtimer CBCR。cmain 里
  1.5 s 绿屏 = 供电成功，5 s 红屏 = 失败，v31 观察到绿屏。
- 结论：**MSM8994 上 SCM 调用是复位主因**；GPU 供电可以纯寄存器完成。

## v32 改了什么

1. `NativeDisplay::presentFitted()`：缩放帧先在 `outrow`（普通缓存内存）里按行拼好，再对面板
   （write-combined）做一次 `memcpy`。旧代码对每个输出像素做一次带分支的 4 字节 WC 写
   （1079 次/行 × 1920 行），这是每帧 50–110 ms 的主要来源。垂直放大重复的源行
   （1334 → 1920，586 行重复）只组装一次，重复行直接再拷一次。
2. `NativeDisplay::vsyncFired()`：`setTimeoutUS()` 移到回调**开头**。它按“现在”计时，放在拷贝之后
   会让 vsync 周期 = 33 ms + 拷贝时间；拷贝 50–110 ms 时实际只有 7–12 fps，这也是“非常卡”的直接原因。
3. `cmdline-v32.txt`：去掉 `-v`（内核全程 fb console 打印）、`procmon=10 procmon_tasks=0`
   （每 10 秒遍历所有任务/线程）、`nativesample=launchd`（栈采样）。NATLOG 由 console ring 落盘，
   与 `-v` 无关，诊断能力不变。`lumiafb_hz` 保持 30。
4. `cmdline-v32.txt` 加 `nativegpu=0`：`NativeAdreno430::start()` 默认 `nativegpu=1`，起一个线程
   先 `IOSleep(10 s)`，然后无条件 bring-up（不看 `suzurangl`）：三次 `checkpoint()` 各睡 2.5 s、
   写 `RBBM_POWER_CNTL_IP`、加载 PM4/PFP 微码、`CP_MEM_WRITE` 自检再等最多 2 s。v29 因为 GPU
   没上电，`poweredByLoader()` 直接返回 false，这条路是空转；v31 上电后它第一次真正执行，
   一旦 GPU 不响应就可能把总线拖住——这最符合 v31「30 分钟进不了系统」。GPU 路线暂停期间
   `nativegpu=0` 没有代价。

## 量化预期

- 每帧写入面板 8.3 MB、读取源表面约 4 MB（1334 行 × 3000 B）；行 memcpy 走流式存储，
  预计 fitted copy 从 50–110 ms 降到个位数到十几 ms。
- vsync 周期回到 33 ms 量级后，backboardd 的软件渲染才有 30 fps 的时间预算；
  启动阶段（SpringBoard 大量首帧）也应明显缩短。

## 仍然存在的显示限制

- 画布是 ADT 里的 750×1334 @2x（`sumire-smp8-iphone8d.adt`），被最近邻放大到 1079×1920，
  非整数比例，清晰度和成本都不是最优。若后续要 1:1，可用 360×640 @3x（= 1080×1920）重建 ADT，
  但会改变 UIKit 的点尺寸，需单独验证。
- 翻页/GPU 直写面板（`suzurangl=1`）仍是实验路线；MDP5 的 pipe DMA 只能读 LK continuous-splash
  carveout（0x03400000–0x05600000），GPU pool 里的缓冲不能直接给 pipe 扫描。
