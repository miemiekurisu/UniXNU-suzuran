# v72: the MDP command clock never took the 171 MHz vote, and one canvas copy costs 13 ms

Two measurements on the running v71 system, both from the console channel.

## The canvas copy is the frame budget

`@@scale 1` moves the 750x1334 canvas into the panel's pipe so QSEED can upscale it. The copy that
feeds the pipe wrote 4,002,000 bytes a frame into the carveout buffer, whose kernel mapping is not
cached, and the driver's own counter says what that costs:

    1 canvas copies, 12922 us each (the pipe scales; 0 frames left out)

12.9 ms out of a 33 ms frame at `lumiafb_hz=30`. The same 4 MB written into cached memory is a
fraction of that, and the copy disappears entirely if the pipe can be pointed at the client's own
surface, so both are candidates once the pipe itself is known good.

## The pipe is running at GPLL0 / 7

`cmdline-v61.txt` carries `lumiafbmdpclk=171`, and NativeDisplay's start() writes
`MDP_CMD_RCGR`'s CFG for that rate. Read back from the host:

    @@ fd8c2044: 0d 05 00 00

CFG 0x0000050d is SRC_SEL 5, divider 13, which is the loader's GPLL0 / 7 = 85.71 MHz; the value the
boot argument asks for is 0x506 (divider 6). So the argument did not reach the register, and the
pipe that is now also QSEED-upscaling a full 1080x1920 frame every vsync is running at the lowest
OPP in `ftbl_mdp_clk_src[]`. That matches the symptom the screen shows while nothing is drawing: a
whole-screen corruption for a few milliseconds every so often, which is what a pipe that falls
behind its own fetch looks like.

## What v72 adds

`@@clk` reads MDP_CMD_RCGR's CFG, `@@clk <raw>` writes it and waits for the update bit:

    @@clk           -> @@ clk: MDP_CMD_RCGR cfg 0x50d
    @@clk 0x506     -> 171.43 MHz (GPLL0 / 3.5)
    @@clk 0x50d     -> back to the loader's 85.71 MHz

The write path is the same one `lumiafbmdpclk` uses, so a working `@@clk 0x506` also tells us the
boot argument can be made to work by finding out why start()'s write did not stick.