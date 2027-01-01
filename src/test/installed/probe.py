"""Finds out what the build machine lets a test do. Temporary."""

import os
import shutil
import subprocess
import sys
import time
import traceback

import windows_desktop as desktop


def report(title, lines):
    text = "\n".join(lines)[:3900]
    text = text.replace("%", "%25").replace("\r", "").replace("\n", "%0A")
    print("::notice title=%s::%s" % (title, text), flush=True)


def probe_desktop():
    lines = desktop.describe()
    lines.append("openssl: %s" % shutil.which("openssl"))
    lines.append("free on C: %.0f GB" % (shutil.disk_usage("C:\\").free / 1e9))
    for window in desktop.windows(visible=True)[:25]:
        lines.append(window.describe())
    front = desktop.foreground_window()
    lines.append("in front: " + (front.describe() if front else "nothing"))
    report("desktop", lines)


def probe_mouse():
    lines = []
    lines.append("mouse at %s" % (desktop.mouse_position(),))
    desktop.move_mouse_to(400, 300)
    time.sleep(0.2)
    lines.append("moved to 400, 300: %s" % (desktop.mouse_position(),))
    for _ in range(10):
        desktop.move_mouse(20)
        time.sleep(0.005)
    time.sleep(0.2)
    lines.append("moved by 200: %s" % (desktop.mouse_position(),))
    report("mouse", lines)


def probe_explorer():
    lines = []
    root = "C:\\explorer-probe"
    shutil.rmtree(root, ignore_errors=True)
    os.makedirs(root + "\\from")
    os.makedirs(root + "\\to")
    os.makedirs(root + "\\to2")
    with open(root + "\\from\\small.txt", "w") as f:
        f.write("small")
    block = os.urandom(1 << 20)
    with open(root + "\\from\\large.bin", "wb") as f:
        for _ in range(3000):
            f.write(block)
    desktop.show_ribbon()

    start = time.monotonic()
    source = desktop.open_folder_of(root + "\\from\\small.txt")
    lines.append("source window after %.1f s: %s" % (time.monotonic() - start, source.describe()))
    desktop.copy_text("before")
    front = desktop.foreground_window()
    lines.append("in front: " + (front.describe() if front else "nothing"))
    desktop.press("ctrl", "c")
    copied = desktop.wait_for(lambda: "CF_HDROP" in desktop.clipboard_formats(), 5)
    lines.append("Ctrl+C: %s, formats %s" % (copied, desktop.clipboard_formats()))

    target = desktop.open_folder(root + "\\to")
    desktop.click_into_folder(target)
    front = desktop.foreground_window()
    lines.append("in front: " + (front.describe() if front else "nothing"))
    start = time.monotonic()
    desktop.press("ctrl", "v")
    pasted = desktop.wait_for(lambda: os.path.exists(root + "\\to\\small.txt"), 10)
    lines.append("Ctrl+V: %s after %.2f s" % (pasted, time.monotonic() - start))

    lines.append(desktop.powershell(
        "$s = New-Object -ComObject Shell.Application\n"
        "foreach ($w in $s.Windows()) { $w.FullName + ' ' + $w.LocationURL + ' ' + $w.HWND }\n"
        "foreach ($w in $s.Windows()) { if ($w.LocationURL -like '*/to') { "
        "'texts: ' + $w.Document.Folder.Title } }"))
    report("explorer", lines)

    # a large file, to see the window with the progress
    lines = []
    source2 = desktop.open_folder_of(root + "\\from\\large.bin")
    desktop.press("ctrl", "c")
    time.sleep(1)
    target2 = desktop.open_folder(root + "\\to2")
    desktop.click_into_folder(target2)
    known = {w.handle for w in desktop.windows()}
    start = time.monotonic()
    desktop.press("ctrl", "v")
    seen = {}
    while time.monotonic() - start < 20:
        for window in desktop.windows():
            if window.handle not in known:
                text = "%s '%s' %s" % (window.kind, window.title(),
                                       "visible" if window.visible() else "hidden")
                if text not in seen:
                    seen[text] = time.monotonic() - start
                    if window.kind == "OperationStatusWindow" and window.visible():
                        lines.append("texts: " + window.texts().replace("\n", " | "))
        path = root + "\\to2\\large.bin"
        if os.path.exists(path) and os.path.getsize(path) == 3000 << 20 and \
                time.monotonic() - start > 2 and not desktop.windows("OperationStatusWindow"):
            break
        time.sleep(0.05)
    lines.append("done after %.1f s" % (time.monotonic() - start))
    lines += ["%.2f s: %s" % (at, text) for text, at in seen.items()]
    report("large file", lines)
    for window in (source, target, source2, target2):
        window.close()


def probe_disconnected():
    lines = []
    system = os.path.join(os.environ["SystemRoot"], "System32")
    try:
        result = subprocess.run([system + "\\tsdiscon.exe"], stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=60, universal_newlines=True)
        lines.append("tsdiscon: %d %s" % (result.returncode, result.stdout.strip()))
        time.sleep(10)
        lines += desktop.describe()
        result = subprocess.run([system + "\\tscon.exe", str(desktop.session()), "/dest:console"],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60,
                                universal_newlines=True)
        lines.append("tscon: %d %s" % (result.returncode, result.stdout.strip()))
        time.sleep(5)
        lines += desktop.describe()
    finally:
        report("nobody at the console", lines)


for name in sys.argv[1:]:
    try:
        globals()["probe_" + name]()
    except Exception:
        report("failed: " + name, traceback.format_exc().splitlines())
