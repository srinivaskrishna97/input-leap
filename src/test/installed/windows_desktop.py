"""The Windows desktop that the tests run on: what a user does with it, and what a user sees."""

import ctypes
import os
import platform
import socket
import subprocess
import sys
import time
from ctypes import wintypes

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
advapi32 = ctypes.WinDLL("advapi32", use_last_error=True)

CF_UNICODETEXT = 13
CF_HDROP = 15
GMEM_MOVEABLE = 0x0002
HWND_MESSAGE = -3
SMTO_ABORTIFHUNG = 0x0002
WM_GETTEXT = 0x000D
WM_CLOSE = 0x0010
PBM_GETRANGE = 0x0407
PBM_GETPOS = 0x0408
SW_MINIMIZE = 6
GA_ROOT = 2

MOUSEEVENTF_MOVE = 0x0001
MOUSEEVENTF_LEFTDOWN = 0x0002
MOUSEEVENTF_LEFTUP = 0x0004
MOUSEEVENTF_ABSOLUTE = 0x8000
KEYEVENTF_KEYUP = 0x0002

KEYS = {
    "a": 0x41, "c": 0x43, "v": 0x56, "ctrl": 0x11, "alt": 0x12, "enter": 0x0D, "esc": 0x1B,
}

PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
TOKEN_ASSIGN_PRIMARY = 0x0001
TOKEN_DUPLICATE = 0x0002
TOKEN_QUERY = 0x0008
TOKEN_ADJUST_DEFAULT = 0x0080
TOKEN_ADJUST_SESSIONID = 0x0100
SECURITY_IMPERSONATION = 2
TOKEN_PRIMARY = 1
TOKEN_SESSION_ID = 12
CREATE_NO_WINDOW = 0x08000000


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


class StartupInfo(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("lpReserved", wintypes.LPWSTR),
                ("lpDesktop", wintypes.LPWSTR), ("lpTitle", wintypes.LPWSTR),
                ("dwX", wintypes.DWORD), ("dwY", wintypes.DWORD), ("dwXSize", wintypes.DWORD),
                ("dwYSize", wintypes.DWORD), ("dwXCountChars", wintypes.DWORD),
                ("dwYCountChars", wintypes.DWORD), ("dwFillAttribute", wintypes.DWORD),
                ("dwFlags", wintypes.DWORD), ("wShowWindow", wintypes.WORD),
                ("cbReserved2", wintypes.WORD), ("lpReserved2", wintypes.LPVOID),
                ("hStdInput", wintypes.HANDLE), ("hStdOutput", wintypes.HANDLE),
                ("hStdError", wintypes.HANDLE)]


class ProcessInformation(ctypes.Structure):
    _fields_ = [("hProcess", wintypes.HANDLE), ("hThread", wintypes.HANDLE),
                ("dwProcessId", wintypes.DWORD), ("dwThreadId", wintypes.DWORD)]


WNDENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)


def _declare(library, name, result, *arguments):
    function = getattr(library, name)
    function.restype = result
    function.argtypes = arguments


_declare(user32, "SendInput", wintypes.UINT, wintypes.UINT, ctypes.POINTER(Input), ctypes.c_int)
_declare(user32, "GetCursorPos", wintypes.BOOL, ctypes.POINTER(wintypes.POINT))
_declare(user32, "GetSystemMetrics", ctypes.c_int, ctypes.c_int)
_declare(user32, "MapVirtualKeyW", wintypes.UINT, wintypes.UINT, wintypes.UINT)
_declare(user32, "GetAsyncKeyState", ctypes.c_short, ctypes.c_int)
_declare(user32, "GetWindowTextW", ctypes.c_int, wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
_declare(user32, "EnumWindows", wintypes.BOOL, WNDENUMPROC, wintypes.LPARAM)
_declare(user32, "EnumChildWindows", wintypes.BOOL, wintypes.HWND, WNDENUMPROC, wintypes.LPARAM)
_declare(user32, "IsWindowVisible", wintypes.BOOL, wintypes.HWND)
_declare(user32, "IsWindow", wintypes.BOOL, wintypes.HWND)
_declare(user32, "IsHungAppWindow", wintypes.BOOL, wintypes.HWND)
_declare(user32, "GetClassNameW", ctypes.c_int, wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
_declare(user32, "GetWindowRect", wintypes.BOOL, wintypes.HWND, ctypes.POINTER(wintypes.RECT))
_declare(user32, "GetForegroundWindow", wintypes.HWND)
_declare(user32, "GetShellWindow", wintypes.HWND)
_declare(user32, "WindowFromPoint", wintypes.HWND, wintypes.POINT)
_declare(user32, "GetAncestor", wintypes.HWND, wintypes.HWND, wintypes.UINT)
_declare(user32, "ShowWindowAsync", wintypes.BOOL, wintypes.HWND, ctypes.c_int)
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
_declare(user32, "RegisterClipboardFormatW", wintypes.UINT, wintypes.LPCWSTR)
_declare(user32, "IsClipboardFormatAvailable", wintypes.BOOL, wintypes.UINT)
_declare(user32, "GetClipboardSequenceNumber", wintypes.DWORD)
_declare(user32, "GetProcessWindowStation", wintypes.HANDLE)
_declare(user32, "GetThreadDesktop", wintypes.HANDLE, wintypes.DWORD)
_declare(user32, "OpenInputDesktop", wintypes.HANDLE, wintypes.DWORD, wintypes.BOOL,
         wintypes.DWORD)
_declare(user32, "CloseDesktop", wintypes.BOOL, wintypes.HANDLE)
_declare(user32, "GetUserObjectInformationW", wintypes.BOOL, wintypes.HANDLE, ctypes.c_int,
         wintypes.LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD))
_declare(kernel32, "GetCurrentThreadId", wintypes.DWORD)
_declare(kernel32, "GetCurrentProcessId", wintypes.DWORD)
_declare(kernel32, "GetCurrentProcess", wintypes.HANDLE)
_declare(kernel32, "ProcessIdToSessionId", wintypes.BOOL, wintypes.DWORD,
         ctypes.POINTER(wintypes.DWORD))
_declare(kernel32, "WTSGetActiveConsoleSessionId", wintypes.DWORD)
_declare(kernel32, "GlobalAlloc", wintypes.HGLOBAL, wintypes.UINT, ctypes.c_size_t)
_declare(kernel32, "GlobalLock", wintypes.LPVOID, wintypes.HGLOBAL)
_declare(kernel32, "GlobalUnlock", wintypes.BOOL, wintypes.HGLOBAL)
_declare(kernel32, "OpenProcess", wintypes.HANDLE, wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
_declare(kernel32, "CloseHandle", wintypes.BOOL, wintypes.HANDLE)
_declare(advapi32, "OpenProcessToken", wintypes.BOOL, wintypes.HANDLE, wintypes.DWORD,
         ctypes.POINTER(wintypes.HANDLE))
_declare(advapi32, "DuplicateTokenEx", wintypes.BOOL, wintypes.HANDLE, wintypes.DWORD,
         wintypes.LPVOID, ctypes.c_int, ctypes.c_int, ctypes.POINTER(wintypes.HANDLE))
_declare(advapi32, "CreateProcessWithTokenW", wintypes.BOOL, wintypes.HANDLE, wintypes.DWORD,
         wintypes.LPCWSTR, wintypes.LPWSTR, wintypes.DWORD, wintypes.LPVOID, wintypes.LPCWSTR,
         ctypes.POINTER(StartupInfo), ctypes.POINTER(ProcessInformation))
_declare(advapi32, "SetTokenInformation", wintypes.BOOL, wintypes.HANDLE, ctypes.c_int,
         wintypes.LPVOID, wintypes.DWORD)
_declare(advapi32, "CreateProcessAsUserW", wintypes.BOOL, wintypes.HANDLE, wintypes.LPCWSTR,
         wintypes.LPWSTR, wintypes.LPVOID, wintypes.LPVOID, wintypes.BOOL, wintypes.DWORD,
         wintypes.LPVOID, wintypes.LPCWSTR, ctypes.POINTER(StartupInfo),
         ctypes.POINTER(ProcessInformation))


def powershell(script, timeout=60):
    """Runs a script with Windows PowerShell and returns what it prints."""
    result = subprocess.run(
        ["powershell.exe", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
         "-Command", "-"],
        input=script + "\n", stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout,
        universal_newlines=True, errors="replace")
    return result.stdout.strip()


def run_as_user(command_line):
    """Starts a program with the rights that the programs of the user have, which are fewer than
    those of the tests, and returns its process number."""
    shell = wintypes.DWORD()
    user32.GetWindowThreadProcessId(user32.GetShellWindow(), ctypes.byref(shell))
    process = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, shell.value)
    token = wintypes.HANDLE()
    copy = wintypes.HANDLE()
    try:
        if not (process and
                advapi32.OpenProcessToken(process, TOKEN_DUPLICATE, ctypes.byref(token)) and
                advapi32.DuplicateTokenEx(
                    token, TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE |
                    TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID, None, SECURITY_IMPERSONATION,
                    TOKEN_PRIMARY, ctypes.byref(copy))):
            raise OSError("cannot take the rights of the desktop (error %d)" %
                          ctypes.get_last_error())
        startup = StartupInfo()
        startup.cb = ctypes.sizeof(startup)
        started = ProcessInformation()
        if not advapi32.CreateProcessWithTokenW(
                copy, 0, None, ctypes.create_unicode_buffer(command_line), 0, None, None,
                ctypes.byref(startup), ctypes.byref(started)):
            raise OSError("cannot start %s (error %d)" % (command_line, ctypes.get_last_error()))
        kernel32.CloseHandle(started.hThread)
        kernel32.CloseHandle(started.hProcess)
        return started.dwProcessId
    finally:
        for handle in (copy, token, process):
            if handle:
                kernel32.CloseHandle(handle)


def wait_for(condition, seconds, step=0.05):
    """Waits until the condition holds and returns its value, or the last one if time is up."""
    end = time.monotonic() + seconds
    while True:
        value = condition()
        if value or time.monotonic() >= end:
            return value
        time.sleep(step)


# the mouse and the keyboard
#
# Windows takes input from a program only as long as no window of a program with more rights is in
# front. InputLeap has the rights of the system, and a window of it is in front while the mouse is on
# another computer. In place of a real mouse and a real keyboard, which don't have that problem, there
# is a program with the same rights on the desktop of the user. Only the system itself can start it.

_hands = None


def start_hands():
    """Starts the program that moves the mouse and presses the keys from now on."""
    global _hands
    name = "InputLeap test"
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(30)
        program = '"%s" "%s" start-hands %d %d' % (sys.executable, os.path.abspath(__file__),
                                                   session(), listener.getsockname()[1])
        for arguments in (["/create", "/tn", name, "/ru", "SYSTEM", "/rl", "HIGHEST", "/sc", "once",
                           "/st", "00:00", "/tr", program, "/f"], ["/run", "/tn", name]):
            subprocess.run(["schtasks.exe"] + arguments, stdout=subprocess.DEVNULL, check=True)
        connection, _ = listener.accept()
    connection.settimeout(30)
    connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    said = connection.makefile("r", encoding="utf-8").readline().strip()
    if said != "ready":
        raise RuntimeError("cannot use the mouse and the keyboard: " + said)
    _hands = connection
    for place in ((200, 200), (300, 250)):
        move_mouse_to(*place)
        if not wait_for(lambda: mouse_position() == place, 2, 0.001):
            raise RuntimeError("the mouse is at %s instead of %s" % (mouse_position(), place))


def _start_on_desktop(number, command_line):
    """Starts a program on the desktop of a session, with the rights of this one."""
    def done(result):
        if not result:
            raise OSError("cannot start %s (error %d)" % (command_line, ctypes.get_last_error()))

    token = wintypes.HANDLE()
    copy = wintypes.HANDLE()
    rights = (TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_ADJUST_DEFAULT |
              TOKEN_ADJUST_SESSIONID)
    done(advapi32.OpenProcessToken(kernel32.GetCurrentProcess(), rights, ctypes.byref(token)))
    done(advapi32.DuplicateTokenEx(token, rights, None, SECURITY_IMPERSONATION, TOKEN_PRIMARY,
                                   ctypes.byref(copy)))
    done(advapi32.SetTokenInformation(copy, TOKEN_SESSION_ID,
                                      ctypes.byref(wintypes.DWORD(number)), 4))
    startup = StartupInfo()
    startup.cb = ctypes.sizeof(startup)
    startup.lpDesktop = "winsta0\\default"
    done(advapi32.CreateProcessAsUserW(
        copy, None, ctypes.create_unicode_buffer(command_line), None, None, False, CREATE_NO_WINDOW,
        None, None, ctypes.byref(startup), ctypes.byref(ProcessInformation())))


def _be_hands(port):
    """Takes input from the tests and hands it to Windows, until the tests end."""
    with socket.create_connection(("127.0.0.1", port), timeout=30) as connection:
        connection.settimeout(None)
        connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        connection.sendall(b"ready\n")
        size = ctypes.sizeof(Input)
        data = b""
        while True:
            more = connection.recv(size - len(data))
            if not more:
                return
            data += more
            if len(data) == size:
                taken = user32.SendInput(1, ctypes.byref(Input.from_buffer_copy(data)), size)
                connection.sendall(b"+" if taken == 1 else b"-")
                data = b""


def _send(kind, **fields):
    data = Input()
    data.type = kind
    target = data.u.mi if kind == 0 else data.u.ki
    for name, value in fields.items():
        setattr(target, name, value)
    _hands.sendall(bytes(data))
    if _hands.recv(1) != b"+":
        raise OSError("Windows did not take the input")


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
    # Windows cuts off when it turns this into pixels, so it has to be rounded up
    _send(0, dx=-(-x * 65536 // width), dy=-(-y * 65536 // height),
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

    def ask(self, message, number=0, text=None):
        """Sends a message to the window, but does not wait for one that is busy."""
        result = ctypes.c_size_t()
        user32.SendMessageTimeoutW(self.handle, message, number, text, SMTO_ABORTIFHUNG, 1000,
                                   ctypes.byref(result))
        return result.value

    def title(self):
        """The title of a window, which Windows knows even if the window is busy."""
        text = ctypes.create_unicode_buffer(512)
        user32.GetWindowTextW(self.handle, text, 512)
        return text.value

    def text(self):
        """What a control in a window says."""
        text = ctypes.create_unicode_buffer(512)
        self.ask(WM_GETTEXT, 512, text)
        return text.value

    def children(self):
        handles = []

        def add(handle, _):
            handles.append(handle)
            return True

        user32.EnumChildWindows(self.handle, WNDENUMPROC(add), 0)
        return [Window(handle) for handle in handles]

    def texts(self):
        """What can be read in the window, as far as it consists of classic controls."""
        found = [child.text() for child in self.children() if child.visible()]
        return [text for text in found if text]

    def progress(self):
        """How far the progress bar in the window is, in percent, or None if it has none."""
        for child in self.children():
            if child.kind == "msctls_progress32":
                low, high = child.ask(PBM_GETRANGE, 1), child.ask(PBM_GETRANGE, 0)
                return 100 * (child.ask(PBM_GETPOS) - low) // max(high - low, 1)
        return None

    def rectangle(self):
        rect = wintypes.RECT()
        user32.GetWindowRect(self.handle, ctypes.byref(rect))
        return rect.left, rect.top, rect.right, rect.bottom

    def control(self, name, action):
        """Uses a control of the window, given the end of its name, and returns what the script
        prints. It finds the control as $control."""
        return powershell(
            "Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes\n"
            "$window = [System.Windows.Automation.AutomationElement]::FromHandle([IntPtr]%d)\n"
            "$control = $window.FindAll([System.Windows.Automation.TreeScope]::Descendants, "
            "[System.Windows.Automation.Condition]::TrueCondition) | "
            "Where-Object { $_.Current.AutomationId -like '*%s' } | Select-Object -First 1\n"
            "%s" % (self.handle, name, action))

    def type_into(self, name, text):
        self.control(name, "$control.GetCurrentPattern([System.Windows.Automation.ValuePattern]::"
                           "Pattern).SetValue('%s')" % text)

    def read_from(self, name):
        return self.control(name, "$control.GetCurrentPattern([System.Windows.Automation."
                                  "ValuePattern]::Pattern).Current.Value")

    def push(self, name):
        return self.control(name, "$control.GetCurrentPattern([System.Windows.Automation."
                                  "InvokePattern]::Pattern).Invoke()")

    def place_of(self, name):
        """Where a file or folder is in a window of Explorer, which may not show what kind of file
        it is."""
        said = powershell(
            "Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes\n"
            "$window = [System.Windows.Automation.AutomationElement]::FromHandle([IntPtr]%d)\n"
            "$kind = New-Object System.Windows.Automation.PropertyCondition("
            "[System.Windows.Automation.AutomationElement]::ControlTypeProperty, "
            "[System.Windows.Automation.ControlType]::ListItem)\n"
            "$item = $window.FindAll([System.Windows.Automation.TreeScope]::Descendants, $kind) | "
            "Where-Object { @('%s', '%s') -contains $_.Current.Name } | Select-Object -First 1\n"
            "if ($item) { $place = $item.Current.BoundingRectangle; "
            "'{0} {1}' -f [int]($place.X + [Math]::Min(50, $place.Width / 2)), "
            "[int]($place.Y + $place.Height / 2) }\n" % (
                self.handle, name, os.path.splitext(name)[0]))
        numbers = said.split()
        if len(numbers) != 2 or not all(number.isdigit() for number in numbers):
            raise RuntimeError("'%s' is not in %s: %s" % (name, self.describe(), said))
        return int(numbers[0]), int(numbers[1])

    def close(self):
        user32.PostMessageW(self.handle, WM_CLOSE, 0, 0)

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


def clear_desktop():
    """Puts away all windows, so that no click can end up in the console of the build machine."""
    for window in windows(visible=True):
        if window.kind not in ("Progman", "Shell_TrayWnd", "Windows.UI.Core.CoreWindow") and \
                window.title():
            user32.ShowWindowAsync(window.handle, SW_MINIMIZE)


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
    # Explorer hands this over to the process that the taskbar belongs to, as for a double click
    run_as_user("explorer.exe " + arguments)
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


def held_keys():
    """The codes of the keys and mouse buttons that are held down."""
    return [code for code in range(1, 255) if user32.GetAsyncKeyState(code) & 0x8000]


def keyboard():
    """What gets the keys that are pressed, and which are held down."""
    return powershell(
        "Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes\n"
        "$focus = [System.Windows.Automation.AutomationElement]::FocusedElement.Current\n"
        "'the keyboard is at \"{0}\", {1}, class {2}, of process {3}' -f $focus.Name, "
        "$focus.ControlType.ProgrammaticName, $focus.ClassName, $focus.ProcessId\n") + \
        ", held down: %s" % held_keys()


def free_place(window):
    """Where no files are in a window of Explorer."""
    left, top, right, bottom = window.rectangle()
    x, y = left + (right - left) * 7 // 10, top + (bottom - top) * 8 // 10
    under = user32.GetAncestor(user32.WindowFromPoint(wintypes.POINT(x, y)), GA_ROOT)
    if under != window.handle:
        raise RuntimeError("%s is covered by %s" % (window.describe(), Window(under).describe()))
    return x, y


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


def has_format(name):
    """Whether the clipboard has the format. Other programs can use the clipboard meanwhile."""
    number = CF_HDROP if name == "CF_HDROP" else user32.RegisterClipboardFormatW(name)
    return bool(user32.IsClipboardFormatAvailable(number))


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


def wait_for_text(text, seconds):
    """Waits until the text is on the clipboard, and returns whether it is."""
    seen = None

    def arrived():
        # don't keep others from using the clipboard as long as nothing has changed
        nonlocal seen
        number = user32.GetClipboardSequenceNumber()
        if number == seen:
            return False
        seen = number
        return clipboard_text() == text
    return wait_for(arrived, seconds, 0.005)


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


# programs and files

def processes(name):
    """The running processes of a program: their numbers and their sessions."""
    output = subprocess.run(["tasklist.exe", "/fi", "imagename eq " + name, "/fo", "csv", "/nh"],
                            stdout=subprocess.PIPE, universal_newlines=True, check=True).stdout
    found = []
    for line in output.splitlines():
        fields = line.strip().strip('"').split('","')
        if len(fields) >= 4:
            found.append((int(fields[1]), int(fields[3])))
    return found


def in_use(path):
    """Whether a program still works on the file."""
    try:
        os.rename(path, path)
        return False
    except OSError:
        return os.path.exists(path)


def take_picture(path):
    """Takes a picture of the screen, in the background."""
    script = ("Add-Type -AssemblyName System.Drawing\n"
              "$picture = New-Object System.Drawing.Bitmap %d, %d\n"
              "$graphics = [System.Drawing.Graphics]::FromImage($picture)\n"
              "$graphics.CopyFromScreen(0, 0, 0, 0, $picture.Size)\n"
              "$picture.Save('%s')\n" % (screen_size() + (path,)))
    subprocess.Popen(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", script],
                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                     stderr=subprocess.DEVNULL)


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
    if sys.argv[1:2] == ["start-hands"]:
        try:
            _start_on_desktop(int(sys.argv[2]), '"%s" "%s" hands %s' % (
                sys.executable, os.path.abspath(__file__), sys.argv[3]))
        except OSError as problem:
            with socket.create_connection(("127.0.0.1", int(sys.argv[3]))) as tests:
                tests.sendall(str(problem).encode("utf-8") + b"\n")
    elif sys.argv[1:2] == ["hands"]:
        _be_hands(int(sys.argv[2]))
    else:
        print(os.linesep.join(describe()))
