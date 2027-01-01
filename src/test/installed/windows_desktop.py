"""The Windows desktop that the tests run on: what a user does with it, and what a user sees."""

import ctypes
import os
import platform
import subprocess
import sys
import time
from ctypes import wintypes

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
shell32 = ctypes.WinDLL("shell32", use_last_error=True)

CF_UNICODETEXT = 13
CF_HDROP = 15
GMEM_MOVEABLE = 0x0002
HWND_MESSAGE = -3
SMTO_ABORTIFHUNG = 0x0002
WM_GETTEXT = 0x000D
WM_CLOSE = 0x0010

MOUSEEVENTF_MOVE = 0x0001
MOUSEEVENTF_LEFTDOWN = 0x0002
MOUSEEVENTF_LEFTUP = 0x0004
MOUSEEVENTF_ABSOLUTE = 0x8000
KEYEVENTF_KEYUP = 0x0002

KEYS = {
    "a": 0x41, "c": 0x43, "v": 0x56, "ctrl": 0x11, "alt": 0x12, "enter": 0x0D, "esc": 0x1B,
}


class MouseInput(ctypes.Structure):
    _fields_ = [("dx", wintypes.LONG), ("dy", wintypes.LONG), ("mouseData", wintypes.DWORD),
                ("dwFlags", wintypes.DWORD), ("time", wintypes.DWORD),
                ("dwExtraInfo", ctypes.c_size_t)]


class KeyboardInput(ctypes.Structure):
    _fields_ = [("wVk", wintypes.WORD), ("wScan", wintypes.WORD), ("dwFlags", wintypes.DWORD),
                ("time", wintypes.DWORD), ("dwExtraInfo", ctypes.c_size_t)]


class InputUnion(ctypes.Union):
    _fields_ = [("mi", MouseInput), ("ki", KeyboardInput)]


class Input(ctypes.Structure):
    _fields_ = [("type", wintypes.DWORD), ("u", InputUnion)]


WNDENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)


def _declare(library, name, result, *arguments):
    function = getattr(library, name)
    function.restype = result
    function.argtypes = arguments


_declare(user32, "SendInput", wintypes.UINT, wintypes.UINT, ctypes.POINTER(Input), ctypes.c_int)
_declare(user32, "GetCursorPos", wintypes.BOOL, ctypes.POINTER(wintypes.POINT))
_declare(user32, "GetSystemMetrics", ctypes.c_int, ctypes.c_int)
_declare(user32, "MapVirtualKeyW", wintypes.UINT, wintypes.UINT, wintypes.UINT)
_declare(user32, "EnumWindows", wintypes.BOOL, WNDENUMPROC, wintypes.LPARAM)
_declare(user32, "IsWindowVisible", wintypes.BOOL, wintypes.HWND)
_declare(user32, "IsWindow", wintypes.BOOL, wintypes.HWND)
_declare(user32, "IsHungAppWindow", wintypes.BOOL, wintypes.HWND)
_declare(user32, "GetClassNameW", ctypes.c_int, wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
_declare(user32, "GetWindowRect", wintypes.BOOL, wintypes.HWND, ctypes.POINTER(wintypes.RECT))
_declare(user32, "GetForegroundWindow", wintypes.HWND)
_declare(user32, "GetWindowThreadProcessId", wintypes.DWORD, wintypes.HWND,
         ctypes.POINTER(wintypes.DWORD))
_declare(user32, "PostMessageW", wintypes.BOOL, wintypes.HWND, wintypes.UINT, wintypes.WPARAM,
         wintypes.LPARAM)
_declare(user32, "SendMessageTimeoutW", ctypes.c_ssize_t, wintypes.HWND, wintypes.UINT,
         wintypes.WPARAM, wintypes.LPVOID, wintypes.UINT, wintypes.UINT,
         ctypes.POINTER(ctypes.c_size_t))
_declare(user32, "CreateWindowExW", wintypes.HWND, wintypes.DWORD, wintypes.LPCWSTR,
         wintypes.LPCWSTR, wintypes.DWORD, ctypes.c_int, ctypes.c_int, ctypes.c_int,
         ctypes.c_int, wintypes.HWND, wintypes.HMENU, wintypes.HINSTANCE, wintypes.LPVOID)
_declare(user32, "DestroyWindow", wintypes.BOOL, wintypes.HWND)
_declare(user32, "OpenClipboard", wintypes.BOOL, wintypes.HWND)
_declare(user32, "CloseClipboard", wintypes.BOOL)
_declare(user32, "EmptyClipboard", wintypes.BOOL)
_declare(user32, "EnumClipboardFormats", wintypes.UINT, wintypes.UINT)
_declare(user32, "GetClipboardData", wintypes.HANDLE, wintypes.UINT)
_declare(user32, "SetClipboardData", wintypes.HANDLE, wintypes.UINT, wintypes.HANDLE)
_declare(user32, "GetClipboardFormatNameW", ctypes.c_int, wintypes.UINT, wintypes.LPWSTR,
         ctypes.c_int)
_declare(user32, "GetProcessWindowStation", wintypes.HANDLE)
_declare(user32, "GetThreadDesktop", wintypes.HANDLE, wintypes.DWORD)
_declare(user32, "OpenInputDesktop", wintypes.HANDLE, wintypes.DWORD, wintypes.BOOL,
         wintypes.DWORD)
_declare(user32, "CloseDesktop", wintypes.BOOL, wintypes.HANDLE)
_declare(user32, "GetUserObjectInformationW", wintypes.BOOL, wintypes.HANDLE, ctypes.c_int,
         wintypes.LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD))
_declare(kernel32, "GetCurrentThreadId", wintypes.DWORD)
_declare(kernel32, "GetCurrentProcessId", wintypes.DWORD)
_declare(kernel32, "ProcessIdToSessionId", wintypes.BOOL, wintypes.DWORD,
         ctypes.POINTER(wintypes.DWORD))
_declare(kernel32, "WTSGetActiveConsoleSessionId", wintypes.DWORD)
_declare(kernel32, "GlobalAlloc", wintypes.HGLOBAL, wintypes.UINT, ctypes.c_size_t)
_declare(kernel32, "GlobalLock", wintypes.LPVOID, wintypes.HGLOBAL)
_declare(kernel32, "GlobalUnlock", wintypes.BOOL, wintypes.HGLOBAL)


def powershell(script, timeout=60):
    """Runs a script with Windows PowerShell and returns what it prints."""
    result = subprocess.run(
        ["powershell.exe", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
         "-Command", "-"],
        input=script + "\n", stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout,
        universal_newlines=True, errors="replace")
    return result.stdout.strip()


def wait_for(condition, seconds, step=0.05):
    """Waits until the condition holds and returns its value, or the last one if time is up."""
    end = time.monotonic() + seconds
    while True:
        value = condition()
        if value or time.monotonic() >= end:
            return value
        time.sleep(step)


# the mouse and the keyboard

def _send(kind, **fields):
    data = Input()
    data.type = kind
    target = data.u.mi if kind == 0 else data.u.ki
    for name, value in fields.items():
        setattr(target, name, value)
    if user32.SendInput(1, ctypes.byref(data), ctypes.sizeof(Input)) != 1:
        raise OSError("Windows did not take the input (error %d)" % ctypes.get_last_error())


def screen_size():
    return user32.GetSystemMetrics(0), user32.GetSystemMetrics(1)


def mouse_position():
    point = wintypes.POINT()
    user32.GetCursorPos(ctypes.byref(point))
    return point.x, point.y


def move_mouse(dx, dy=0):
    _send(0, dx=dx, dy=dy, dwFlags=MOUSEEVENTF_MOVE)


def move_mouse_to(x, y):
    width, height = screen_size()
    _send(0, dx=(x * 65536 + width // 2) // width, dy=(y * 65536 + height // 2) // height,
          dwFlags=MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE)


def click(x, y):
    move_mouse_to(x, y)
    time.sleep(0.05)
    _send(0, dwFlags=MOUSEEVENTF_LEFTDOWN)
    time.sleep(0.03)
    _send(0, dwFlags=MOUSEEVENTF_LEFTUP)


def press(*names):
    """Presses keys together, e.g. press("ctrl", "v")."""
    codes = [KEYS[name] for name in names]
    for code in codes:
        _send(1, wVk=code, wScan=user32.MapVirtualKeyW(code, 0))
        time.sleep(0.02)
    for code in reversed(codes):
        _send(1, wVk=code, wScan=user32.MapVirtualKeyW(code, 0), dwFlags=KEYEVENTF_KEYUP)
        time.sleep(0.02)


# windows

class Window:
    def __init__(self, handle):
        self.handle = handle
        name = ctypes.create_unicode_buffer(256)
        user32.GetClassNameW(handle, name, 256)
        self.kind = name.value
        process = wintypes.DWORD()
        user32.GetWindowThreadProcessId(handle, ctypes.byref(process))
        self.process = process.value

    def exists(self):
        return bool(user32.IsWindow(self.handle))

    def visible(self):
        return bool(user32.IsWindowVisible(self.handle))

    def hung(self):
        return bool(user32.IsHungAppWindow(self.handle))

    def title(self):
        # asks the window, but does not wait for one that is busy
        text = ctypes.create_unicode_buffer(512)
        result = ctypes.c_size_t()
        user32.SendMessageTimeoutW(self.handle, WM_GETTEXT, 512, text, SMTO_ABORTIFHUNG, 1000,
                                   ctypes.byref(result))
        return text.value

    def rectangle(self):
        rect = wintypes.RECT()
        user32.GetWindowRect(self.handle, ctypes.byref(rect))
        return rect.left, rect.top, rect.right, rect.bottom

    def texts(self):
        """Everything that is written in the window."""
        return powershell(
            "Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes\n"
            "$w = [System.Windows.Automation.AutomationElement]::FromHandle([IntPtr]%d)\n"
            "$w.FindAll([System.Windows.Automation.TreeScope]::Descendants, "
            "[System.Windows.Automation.Condition]::TrueCondition) | "
            "ForEach-Object { $_.Current.Name } | Where-Object { $_ }" % self.handle)

    def close(self):
        user32.PostMessageW(self.handle, WM_CLOSE, 0, None)

    def describe(self):
        left, top, right, bottom = self.rectangle()
        return "%s '%s' %s %dx%d at %d,%d of process %d" % (
            self.kind, self.title(), "visible" if self.visible() else "hidden", right - left,
            bottom - top, left, top, self.process)


def windows(kind=None, visible=None):
    """The windows on the desktop, those in front first."""
    handles = []

    def add(handle, _):
        handles.append(handle)
        return True

    user32.EnumWindows(WNDENUMPROC(add), 0)
    found = [Window(handle) for handle in handles]
    return [w for w in found if (kind is None or w.kind == kind) and
            (visible is None or w.visible() == visible)]


def foreground_window():
    handle = user32.GetForegroundWindow()
    return Window(handle) if handle else None


# Explorer

def show_ribbon():
    """Lets the windows of Explorer show their ribbon, which looks at the clipboard whenever it
    changes, to tell whether there is something to paste."""
    subprocess.run(["reg", "add", r"HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\Ribbon",
                    "/v", "MinimizedStateTabletModeOff", "/t", "REG_DWORD", "/d", "0", "/f"],
                   stdout=subprocess.DEVNULL, check=True)


def _open_explorer(arguments, seconds):
    before = {w.handle for w in windows("CabinetWClass")}
    subprocess.Popen("explorer.exe " + arguments)
    opened = wait_for(lambda: [w for w in windows("CabinetWClass", visible=True)
                               if w.handle not in before], seconds)
    if not opened:
        raise RuntimeError("Explorer did not open a window for " + arguments)
    # it is there before it is ready
    time.sleep(1.5)
    return opened[0]


def open_folder(path, seconds=30):
    """Opens a window for the folder."""
    return _open_explorer('"%s"' % path, seconds)


def open_folder_of(path, seconds=30):
    """Opens a window for the folder that the file is in, with the file selected."""
    return _open_explorer('/select,"%s"' % path, seconds)


def click_into_folder(window):
    """Clicks where no files are, as a user does before pasting."""
    left, top, right, bottom = window.rectangle()
    click(left + (right - left) * 7 // 10, top + (bottom - top) * 8 // 10)
    time.sleep(0.2)


# the clipboard

class Clipboard:
    """Has the clipboard open. Another program may use it for a moment."""

    def __init__(self, window=None, seconds=5):
        self.window = window
        self.seconds = seconds

    def __enter__(self):
        if not wait_for(lambda: user32.OpenClipboard(self.window), self.seconds, 0.01):
            raise OSError("the clipboard is in use (error %d)" % ctypes.get_last_error())
        return self

    def __exit__(self, *_):
        user32.CloseClipboard()


def clipboard_formats():
    """The names of the formats on the clipboard, without asking for their data."""
    names = []
    with Clipboard():
        number = user32.EnumClipboardFormats(0)
        while number:
            name = ctypes.create_unicode_buffer(256)
            if user32.GetClipboardFormatNameW(number, name, 256):
                names.append(name.value)
            else:
                names.append({1: "CF_TEXT", 7: "CF_OEMTEXT", CF_UNICODETEXT: "CF_UNICODETEXT",
                              CF_HDROP: "CF_HDROP", 16: "CF_LOCALE"}.get(number, str(number)))
            number = user32.EnumClipboardFormats(number)
    return names


def clipboard_text():
    """The text on the clipboard, or None. Waits for it, like a program that pastes."""
    with Clipboard():
        data = user32.GetClipboardData(CF_UNICODETEXT)
        if not data:
            return None
        address = kernel32.GlobalLock(data)
        try:
            return ctypes.wstring_at(address) if address else None
        finally:
            kernel32.GlobalUnlock(data)


def copy_text(text):
    """Puts text on the clipboard, like a program that copies."""
    # Windows wants a window for that
    window = user32.CreateWindowExW(0, "Static", "copying", 0, 0, 0, 0, 0, HWND_MESSAGE, None, None,
                                    None)
    try:
        encoded = (text + "\0").encode("utf-16-le")
        memory = kernel32.GlobalAlloc(GMEM_MOVEABLE, len(encoded))
        ctypes.memmove(kernel32.GlobalLock(memory), encoded, len(encoded))
        kernel32.GlobalUnlock(memory)
        with Clipboard(window):
            user32.EmptyClipboard()
            if not user32.SetClipboardData(CF_UNICODETEXT, memory):
                raise OSError("cannot copy (error %d)" % ctypes.get_last_error())
    finally:
        user32.DestroyWindow(window)


# the session

def _object_name(handle):
    name = ctypes.create_unicode_buffer(256)
    size = wintypes.DWORD()
    if not handle or not user32.GetUserObjectInformationW(handle, 2, name, 512,
                                                          ctypes.byref(size)):
        return "?"
    return name.value


def input_desktop():
    """The name of the desktop that gets the input, e.g. Winlogon at the sign-in screen."""
    desktop = user32.OpenInputDesktop(0, False, 0x0001)
    if not desktop:
        return "another one (error %d)" % ctypes.get_last_error()
    name = _object_name(desktop)
    user32.CloseDesktop(desktop)
    return name


def session():
    number = wintypes.DWORD()
    kernel32.ProcessIdToSessionId(kernel32.GetCurrentProcessId(), ctypes.byref(number))
    return number.value


def console_session():
    return kernel32.WTSGetActiveConsoleSessionId()


def describe():
    """What a reader of the results has to know about this computer."""
    lines = ["Windows %s, Python %s" % (platform.version(), sys.version.split()[0]),
             "session %d, console session %d, window station %s, desktop %s, input goes to %s" % (
                 session(), console_session(), _object_name(user32.GetProcessWindowStation()),
                 _object_name(user32.GetThreadDesktop(kernel32.GetCurrentThreadId())),
                 input_desktop()),
             "screen %dx%d" % screen_size()]
    lines += powershell(
        "& \"$env:SystemRoot\\System32\\query.exe\" session\n"
        "'user ' + [Environment]::UserName + ', EnableLUA ' + "
        "(Get-ItemProperty HKLM:\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System)"
        ".EnableLUA\n"
        "(& \"$env:SystemRoot\\System32\\whoami.exe\" /groups | Select-String 'Mandatory Label')"
        ".Line.Trim() -replace '\\s+', ' '\n"
        "Get-Process explorer, LogonUI, winlogon, dwm -ErrorAction SilentlyContinue | "
        "ForEach-Object { $_.Name + ' ' + $_.Id + ' in session ' + $_.SessionId }\n"
    ).splitlines()
    return [line.rstrip() for line in lines if line.strip()]


if __name__ == "__main__":
    print(os.linesep.join(describe()))
