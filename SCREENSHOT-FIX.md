# Screenshot crash fix

Based on upstream tag `v1.4.43`, commit `7be0cf2348d149c6bf5bd882fe91d3bec7d6aebb`.
Branch: `fix/screenshot-capture`.

The VNC plugin has no screenshot callback, so Remmina's toolbar falls back to
`gdk_pixbuf_get_from_window()` on the connection widget. A large, scrolled child
window on Wayland can exceed its native backing buffer. In the investigated
core, the requested 6400 × 2160 logical image became 12800 × 4320 at scale 2.
The Pixman source had those dimensions but a stride of only 2880 32-bit words
(11520 bytes), and the copy faulted on an unmapped source address.

The same failure reproduces with a synthetic GTK event box inside a small
scrolled window: the original capture call exits with SIGSEGV on this machine.
This establishes the GTK window-readback path as the failure mechanism; the
patch avoids that path rather than modifying GTK/Cairo themselves.

The fallback now draws the connection widget into its own checked Cairo image
surface using `gtk_widget_draw()`. It preserves device scaling, captures pixels
outside the viewport, checks capture failures, and derives clipboard pixels
from that image. Protocol-specific screenshot callbacks are unchanged.

## Validation

- Remmina and the regression executable build successfully.
- Original capture (`--legacy`): SIGSEGV on Wayland at scale 2.
- Patched capture: passes Wayland scale 2 and X11 scales 1 and 2.
- Checks image dimensions, red/green pixels at opposite ends of the last row,
  capture after scrolling, clipboard image conversion, and hidden-widget failure.
- The locally built executable loads the installed VNC plugin.
- A real remote VNC screenshot has not yet been exercised with the patched app.

Tests need a display and briefly open a synthetic window. No remote server is used:

```sh
GDK_BACKEND=wayland G_DEBUG=fatal-warnings ./build/tests/test-screenshot
GDK_BACKEND=x11 GDK_SCALE=1 G_DEBUG=fatal-warnings ./build/tests/test-screenshot
GDK_BACKEND=x11 GDK_SCALE=2 G_DEBUG=fatal-warnings ./build/tests/test-screenshot
# Diagnostic reproducer; intentionally crashes on affected systems:
(ulimit -c 0; GDK_BACKEND=wayland ./build/tests/test-screenshot --legacy)
```

## Local build

CMake and Ninja are available in the adjacent `../remmina-build-tools` virtual
environment. Existing system headers and libraries are used. The configured
build installs under `~/.local/opt/remmina-screenshot-fix`, with runtime plugins
from `/usr/lib/remmina/plugins` and runtime shared data from `/usr/share`.
This reuses the same-version distribution plugins; recheck compatibility after
upgrading the distribution Remmina package.

```sh
../remmina-build-tools/bin/cmake --build build -j 4
../remmina-build-tools/bin/cmake --install build
```

Launch using `~/.local/bin/remmina-fixed`. Fully quit any existing Remmina process
first, including its tray instance: Remmina uses a single application instance,
so an already-running packaged version would otherwise handle the launch.
The fixed build uses your normal Remmina settings and profiles.

Some installed optional plugins cannot load because their system dependencies
are absent (FreeRDP, GVNC, KWallet and SPICE); this patch does not provide those
dependencies. VNC, WWW, X2Go, EXEC and the secret-storage plugin load successfully.
