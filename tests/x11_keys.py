"""Exercise the regular input-method path on a test X11 display."""
from contextlib import contextmanager
import ctypes
from ctypes.util import find_library
import re
import shutil
import subprocess
import time


def wait_for(check, seconds=10):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        result = check()
        if result:
            return result
        time.sleep(.04)
    raise AssertionError("Timed out waiting for the client or input method")


def window_tree():
    # Splash windows can disappear between XQueryTree and XGetGeometry.
    # Retry that transient race only, within the caller's existing deadline.
    try:
        return subprocess.check_output(["xwininfo", "-root", "-tree"], text=True, stderr=subprocess.PIPE)
    except subprocess.CalledProcessError as error:
        if "Bad Drawable" in error.stderr or "Bad Window" in error.stderr:
            return None
        raise


class X11Keys:
    def __init__(self):
        self.xlib = ctypes.CDLL(find_library("X11"))
        self.xtest = ctypes.CDLL(find_library("Xtst"))
        pointer = ctypes.c_void_p
        self.xlib.XOpenDisplay.argtypes = [ctypes.c_char_p]
        self.xlib.XOpenDisplay.restype = pointer
        self.xlib.XStringToKeysym.argtypes = [ctypes.c_char_p]
        self.xlib.XStringToKeysym.restype = ctypes.c_ulong
        self.xlib.XKeysymToKeycode.argtypes = [pointer, ctypes.c_ulong]
        self.xlib.XSetInputFocus.argtypes = [pointer, ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong]
        self.xlib.XSync.argtypes = [pointer, ctypes.c_int]
        self.xlib.XCloseDisplay.argtypes = [pointer]
        self.xtest.XTestFakeKeyEvent.argtypes = [pointer, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
        self.display = self.xlib.XOpenDisplay(None)
        assert self.display

    def focus(self, wid):
        self.xlib.XSetInputFocus(self.display, int(wid, 16), 2, 0)
        self.xlib.XSync(self.display, 0)

    def press(self, *names, shift=False):
        modifier = self.xlib.XKeysymToKeycode(self.display, self.xlib.XStringToKeysym(b"Shift_L"))
        if shift:
            self.xtest.XTestFakeKeyEvent(self.display, modifier, 1, 0)
        for name in names:
            key = self.xlib.XKeysymToKeycode(self.display, self.xlib.XStringToKeysym(name.encode()))
            self.xtest.XTestFakeKeyEvent(self.display, key, 1, 0)
            self.xtest.XTestFakeKeyEvent(self.display, key, 0, 0)
        if shift:
            self.xtest.XTestFakeKeyEvent(self.display, modifier, 0, 0)
        self.xlib.XSync(self.display, 0)

    def close(self):
        self.xlib.XCloseDisplay(self.display)


def browser_command(page, profile):
    binary = next((path for name in ("microsoft-edge", "google-chrome", "chromium", "chromium-browser")
                   if (path := shutil.which(name))), None)
    if not binary:
        raise SystemExit("The browser test requires Edge, Chrome or Chromium.")
    return [binary, "--app=" + page.as_uri(), "--user-data-dir=" + str(profile),
            "--no-first-run", "--no-default-browser-check", "--disable-background-networking",
            "--disable-sync", "--disable-gpu", "--ozone-platform=x11", "--password-store=basic"]


@contextmanager
def focused_client(command, title_prefix, controller, stderr=subprocess.DEVNULL):
    keys = X11Keys()
    process = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=stderr)
    try:
        def window():
            if process.poll() is not None:
                raise RuntimeError(f"{command[0]} exited before creating its window")
            tree = window_tree()
            if tree is None:
                return None
            found = re.search(r'^\s*(0x[0-9a-f]+) "' + re.escape(title_prefix), tree, re.MULTILINE)
            return found and found[1]

        wid = wait_for(window, 18)
        keys.focus(wid)

        def focused():
            if "focus:1" in str(controller.DebugInfo()):
                return True
            # Xvfb has no window manager. A browser may focus the DOM before
            # receiving X focus and creating the corresponding input context.
            keys.press("F2")
            return False

        wait_for(focused)
        controller.SetCurrentIM("rime")
        time.sleep(.4)

        def title():
            return subprocess.check_output(["xprop", "-id", wid, "_NET_WM_NAME"], text=True)

        yield keys.press, title
    finally:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        keys.close()
