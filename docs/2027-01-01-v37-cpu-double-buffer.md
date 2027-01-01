# v37：CPU 双缓冲翻页（lumiafb_flip=2）

## 为什么还要一步

v36 让 `present()` 在 `SwapEnd` 里同步执行，消除了"采样到 backboardd 正在改写的表面"的竞争。
但 `presentFitted()` 仍然把整帧 **memcpy 进 MDSS 正在扫描的那块内存**：扫描线扫到正在写的行时，
上半屏是旧内容、下半屏是新内容，接缝处就是撕裂；若某行正写到一半，还会出现垃圾像素。这与
panel 的 TE/命令模式配置无关，是单缓冲本身的问题。

## 改法

`lumiafb_flip=2`（新取值；`1` 仍是原来的 GPU 路径，需要 `suzurangl=1`）：

- 第二块缓冲放在同一个 LK carveout 里：第一块 `0x03400000`，第二块 `0x03400000 + 0x800000`
  （一帧 `0x7f8000` 字节，下一个 MB 边界，互不重叠）。carveout 由 loader 的连续 splash 占用，
  pipe 的 DMA 只读这块区域，不会有别人来分配。
- 新增 `fDrawPixels`：`present()` 的所有写入（console 清屏、图层 memcpy、清边条、`presentFitted`
  的缩放拷贝）都写它；默认等于 `fPixels`，翻页时指向非扫描的那块。
- `swap()` 的同步分支：切到 `1 - fFront`，首次使用先 `bzero`，`present()`，再 `flipTo(back)`
  把 pipe 的 surface 地址换成新的一块。
- `flip=1`（GPU 路径）里"`fFront != 0` 就翻回 0"的逻辑对 CPU 路径关闭，否则每次都会翻回去。
- `probeFlip()` 不再要求 `suzurangl`；`on==2` 时直接走 CPU 翻页，并在 `fPhys != 0x03400000`
  或第二块建不出来时打印一行并退回单缓冲。

## 镜像

| 项 | 值 |
|---|---|
| 内核 | `44ac929249d42acd788da4014cd9af8d77d990c2241587acc9abc653090bef80`（56,672,256 B） |
| 镜像 | `loader-xnu-full33-sumire-v37.img`，sha256 `35eb8a852fedd2656d8bd81efab3e6f1e18f9d72b270ce72577242e94328248e` |
| cmdline | v36 + `lumiafb_flip=2` |

## 验证与判读

1. 先测 v36（只改呈现时机），再测 v37（加双缓冲）——两个变量分开看。
2. v37 进系统后观察下半屏：若撕裂/花屏消失，说明单缓冲竞争就是全部原因。
3. 若画面稳定但明显更卡：`presentFitted` 的整帧拷贝（约 8 MB/帧）在 633 MHz A57 上是主要成本，
   下一步是让 MDSS 自己做缩放（RGB/PP 层）或降低合成分辨率，而不是继续加 CPU。
4. 回退：v36 与 v35safe 镜像都在；`lumiafb_flip=1` 时完全走 v36 的路径。

## 日志

- `NativeDisplay: flip: second buffer surface <id> at 0x03480000 (carveout)`：翻页启用。
- `NativeDisplay: flip: panel memory at 0x... is not the carveout: one buffer`：退回单缓冲。
- `NativeDisplay: N fitted copies, X us each, longest Y us`：每帧拷贝耗时。
