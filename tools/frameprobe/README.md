# PhxAccel frame probe

Run from the logged-in GUI session on the Lenovo with GPU-copy active.
The probe opens a click-through window for 45 seconds. The default mode
moves it with AppKit. The second mode animates a layer in a stationary window.

```sh
clang -fobjc-arc -framework Cocoa -framework QuartzCore motion.m -o motion
./motion >window.raw 2>window.stats
python3 report.py window.raw
./motion layer >layer.raw 2>layer.stats
python3 report.py layer.raw
```

Each row records cumulative display transactions, observed completed flips,
elapsed seconds, callback interval in ms, cumulative synthetic VBL ticks
and the display link target interval in seconds. The report uses counter
differences over common time intervals. Counts are system-wide. A flip can
cross a sample boundary. They do not identify unique pixel contents.
The CPDMA snapshots on stderr refresh asynchronously, so use the raw
counters for interval rates.

## Spaces

Build with `clang -fobjc-arc -framework Cocoa spaces.m -o spaces`. Run
`./spaces 90 >gesture.raw 2>gesture.log` while switching desktops using
the trackpad. This only observes counters. Sample columns are seconds,
VBL, published transactions, latched flips, GPU-copy enabled, surface
waits, transaction failures, active Space change notifications and
deferred acquisitions. A partial gesture need not change active Space.
The observation window includes all desktop activity.

For an independent full-screen transition test, compile transition.m
the same way into two executables with distinct names. Start the first
without arguments and the second a second later with argument fullscreen.
They activate their own windows in alternation for about 30 seconds.
