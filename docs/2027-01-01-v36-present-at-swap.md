# v36：SwapEnd 当场呈现，消除下半屏周期性花屏

## 现象（v35safe，已进系统）

- 进入 iOS 后整体仍卡顿；
- **下半屏周期性花屏闪烁，每次几毫秒**，上半屏基本正常；
- loader 阶段的静态画面已无花屏，所以问题在 XNU 侧的呈现路径。

## 根因

`AppleCLCD::swap()`（`kNativeFBSwapEnd`，backboardd 的线程）只把 swap 记录拷进 `fPending`，
真正的 `present()` 放在下一个 vsync tick 的工作循环线程里跑（`lumiafb_hz=30` → 最多晚 33 ms）。
在这 33 ms 里，backboardd 已经开始把下一帧画进**同一块 IOSurface**；`presentFitted()` 从这块
正在被改写的表面采样，于是画面上部是旧帧、下部是画到一半（或未初始化）的行——就是那几毫秒的
下半屏花屏。仓库里 2026-12-31 的记录已经写过这一点（"抓拍到半帧时出现花屏像素"），当时只靠
降低 `lumiafb_hz` 减少采样次数，没有真正消除竞争。

## 改法

- `NativeDisplay.cpp`：新增 `lumiafb_sync`（默认 1）。开着时 `swap()` 在 `SwapEnd` 里直接
  `present(rec)`，在 backboardd 返回、开始下一帧之前就把这一帧取走；`lumiafb_sync=0` 回到旧的
  延迟到 vsync tick 的路径。
- 新增 `fPresentLock`：`SwapEnd` 的同步呈现与 vsync 线程的呈现互斥（两个路径不会同时写面板）。
- 同步呈现不改变每秒拷贝次数（vsync 30 Hz 时 backboardd 每 tick 一次 swap）。

## 镜像

| 项 | 值 |
|---|---|
| 内核 | `af78b1f9ab0ad5994634c9e432d675c5775b2fdd5324791509d884b5d8577df3`（56,672,256 B） |
| 镜像 | `loader-xnu-full33-sumire-v36.img`，sha256 `6724b4cbac057e7dc3a1bb6c77b00904a1f69bc3f1f6320f92e3e1ac65861a21` |
| cmdline | v35safe + `lumiafb_sync=1` |

## 验证

1. `fastboot boot` v36，进系统后观察下半屏：花屏闪烁应消失（撕裂/卡顿另论）。
2. NATLOG 里 `NativeDisplay: N fitted copies, X us each, longest Y us` 给出每帧拷贝耗时；
   若 `longest` 超过 16.7 ms，说明拷贝本身会追不上扫描，需要再做双缓冲/翻转。
3. 若仍有花屏，下一步查 MDP 的 tear check（`PP0+0x0=1`、`PP0+0x4=(1<<19)|0xd8`）与原厂
   panel dtsi 的 TE 配置。

## 原厂 panel 参数（本轮查证）

`arch/arm/boot/dts/qcom/dsi-panel-sumire.dtsi`：1080x1920，**command mode**，
`h-back-porch 8 / h-pulse 8 / h-front 56`、`v-back-porch 8 / v-pulse 2 / v-front 233`（vtotal 2163），
`h/v border = 0`，`h-sync-skew 0`，60 fps，`te-pin-select 1`、`te-check-enable`、`te-using-te-pin`。
与 loader 的 `PP0+0x8=2163`、DSI 0x5c/0x64 `0x07800438` 一致；面板本身是命令模式，若后续
仍要消除撕裂，方向是让面板走 TE 同步的命令模式刷新，而不是继续在视频模式里抢扫描线。
