"""Tests InputLeap as users have it: installed, started by its service, and used with the mouse, the
keyboard, the clipboard and the Explorer of this computer. Only the other computer is simulated.

usage: python run_windows.py <installer> <folder for logs and pictures> [<older installer>]

It is meant for a build machine that nobody uses: it installs InputLeap, moves the mouse, copies,
pastes, and takes the user off the screen.
"""

import hashlib
import os
import re
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time
import traceback

import windows_desktop as desktop
from simulated_screen import (FILES, TEXT, SimulatedDesktop, SimulatedFile, SimulatedLaptop,
                              parse_contents, parse_files)

PROGRAMS = os.path.join(os.environ["ProgramFiles"], "InputLeap")
LOGS = os.path.join(os.environ["ProgramData"], "InputLeap")
PROFILE = os.path.join(os.environ["LOCALAPPDATA"], "InputLeap")
SETTINGS = r"HKCU\Software\InputLeap\InputLeap"
WINLOGON = r"HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon"
WORK = r"C:\input-leap-test"
HELPER = "input-leap-clipboard.exe"
THIS = "this-pc"
PORT = 24800
SERVICE_PORT = 24801

# what the cable between two computers takes, in bytes per second
CABLE = 100 * 1000 * 1000

# from the command line
INSTALLER = None
RESULTS = None
OLDER = None


class Failure(Exception):
    pass


class NotPossible(Exception):
    """This computer cannot do what the test needs."""


def check(condition, text):
    if not condition:
        raise Failure(text)


def milliseconds(seconds):
    return "%.0f ms" % (seconds * 1000)


def run(*command, seconds=60, may_fail=False):
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            timeout=seconds, universal_newlines=True, errors="replace")
    if result.returncode and not may_fail:
        raise Failure("%s failed with %d: %s" % (" ".join(command), result.returncode,
                                                 result.stdout.strip()))
    return result.stdout


# what the InputLeap window does

def make_certificate(path):
    """Creates the certificate that a computer identifies itself with."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    key, certificate, config = path + ".key", path + ".crt", path + ".cnf"
    with open(config, "w") as file:
        file.write("[req]\ndistinguished_name = name\n[name]\n")
    run("openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "30", "-subj",
        "/CN=InputLeap", "-config", config, "-keyout", key, "-out", certificate)
    with open(path, "wb") as both:
        for part in (key, certificate):
            with open(part, "rb") as source:
                both.write(source.read())
    for part in (key, certificate, config):
        os.remove(part)


def trust(path):
    """Lets the client of this computer trust the server with the certificate."""
    with open(path) as file:
        text = file.read()
    encoded = ssl.PEM_cert_to_DER_cert(text[text.index("-----BEGIN CERTIFICATE"):])
    folder = os.path.join(PROFILE, "SSL", "Fingerprints")
    os.makedirs(folder, exist_ok=True)
    with open(os.path.join(folder, "TrustedServers.txt"), "w") as file:
        file.write("v2:sha256:%s\n" % hashlib.sha256(encoded).hexdigest())


def server_command():
    config = os.path.join(PROFILE, "test.conf")
    with open(config, "w") as file:
        file.write("section: screens\n\t%s:\n\tlaptop:\nend\n\n"
                   "section: links\n\t%s:\n\t\tright = laptop\n\tlaptop:\n\t\tleft = %s\nend\n\n"
                   "section: options\n\trelativeMouseMoves = false\n\tscreenSaverSync = true\n"
                   "\twin32KeepForeground = false\n\tclipboardSharing = true\n"
                   "\tclipboardSharingSize = 3072\n\tswitchCorners = none \n"
                   "\tswitchCornerSize = 0\nend\n\n" % (THIS, THIS, THIS))
    return ["input-leaps.exe", "--disable-client-cert-checking", "-c", config,
            "--address", ":%d" % PORT]


def client_command():
    return ["input-leapc.exe", "[127.0.0.1]:%d" % PORT]


def tell_service(command):
    """Tells the service what to run, as the InputLeap window does when Start is pressed."""
    words = []
    if command:
        words = [os.path.join(PROGRAMS, command[0]), "-f", "--no-tray", "--debug", "DEBUG",
                 "--name", THIS, "--ipc", "--profile-dir", PROFILE,
                 "--log", os.path.join(LOGS, "input-leap.log")] + command[1:]
    text = " ".join('"%s"' % word if "\\" in word else word for word in words).encode("utf-8")
    with socket.create_connection(("127.0.0.1", SERVICE_PORT), timeout=10) as connection:
        connection.sendall(b"IHEL\x01ICMD" + struct.pack(">I", len(text)) + text + b"\x01")
        # the service sends its log until this connection ends
        connection.settimeout(0.5)
        end = time.monotonic() + 1
        while time.monotonic() < end:
            try:
                if not connection.recv(65536):
                    break
            except socket.timeout:
                pass


# the two computers

class AsPc:
    """This computer has the mouse and the keyboard, and the laptop is the other one."""

    name = "as the PC"
    program = "input-leaps.exe"

    def __init__(self):
        self.other = SimulatedLaptop("laptop")
        self._tls = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        self._tls.check_hostname = False
        self._tls.verify_mode = ssl.CERT_NONE
        self._step = 3

    def start(self):
        begin = time.monotonic()
        tell_service(server_command())
        self.reconnect()
        return "the laptop was connected %.1f s after Start" % (time.monotonic() - begin)

    def stop(self):
        self.other.disconnect()
        tell_service([])

    def reconnect(self, seconds=30, buffer=None):
        self.other.connect(("127.0.0.1", PORT), self._tls, seconds, buffer)

    def leave(self):
        """The mouse goes to the other computer."""
        if self.other.active:
            return
        width, height = desktop.screen_size()
        desktop.move_mouse_to(width - 60, height // 2)
        for _ in range(400):
            if self.other.active:
                return
            desktop.move_mouse(8)
            time.sleep(0.005)
        raise Failure("the mouse does not get to the laptop, it is at %s" %
                      (desktop.mouse_position(),))

    def enter(self):
        """The mouse comes here, if it is not here already."""
        for _ in range(400):
            if not self.other.active:
                return
            desktop.move_mouse(-8)
            time.sleep(0.005)
        raise Failure("the mouse does not come back, it is at %s of the laptop" %
                      (self.other.position,))

    def press_with_control(self, letter):
        desktop.press("ctrl", letter)

    def click(self, x, y):
        desktop.click(x, y)

    def mouse_delay(self):
        """How long the mouse takes to follow the hand, in seconds."""
        before = desktop.mouse_position()
        self._step = -self._step
        begin = time.perf_counter()
        desktop.move_mouse(self._step)
        while desktop.mouse_position() == before and time.perf_counter() - begin < 2:
            pass
        return time.perf_counter() - begin


class AsLaptop:
    """The mouse and the keyboard are on the other computer."""

    name = "as the laptop"
    program = "input-leapc.exe"

    def __init__(self, certificate):
        self.other = SimulatedDesktop("pc")
        self._tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self._tls.load_cert_chain(certificate)
        self._place = (300, 300)
        self._step = 3

    def start(self):
        self.other.listen(("127.0.0.1", PORT), self._tls)
        begin = time.monotonic()
        tell_service(client_command())
        self.reconnect()
        return "it was connected %.1f s after Start" % (time.monotonic() - begin)

    def stop(self):
        tell_service([])
        self.other.stop()

    def reconnect(self, seconds=30):
        check(self.other.wait(lambda: self.other.ready, seconds), "no connection to the PC")

    def leave(self):
        self.other.leave()
        time.sleep(0.1)

    def enter(self):
        if self.other.client_active:
            return
        self.other.enter(*self._place)
        check(desktop.wait_for(lambda: desktop.mouse_position() == self._place, 2, 0.005),
              "the mouse is at %s instead of %s" % (desktop.mouse_position(), self._place))

    def press_with_control(self, letter):
        self.other.press_with_control(letter)

    def click(self, x, y):
        self._place = (x, y)
        self.other.click(x, y)

    def mouse_delay(self):
        x, y = self._place
        self._step = -self._step
        target = (x + self._step, y)
        begin = time.perf_counter()
        self.other.move(*target)
        while desktop.mouse_position() != target and time.perf_counter() - begin < 2:
            pass
        return time.perf_counter() - begin


# what a user does

def new_folder(name):
    path = os.path.join(WORK, name)
    shutil.rmtree(path, ignore_errors=True)
    os.makedirs(path)
    return path


def paste_into(window, role=None):
    """Pastes with the mouse and the keyboard that the user has, or with those of this computer."""
    (role.click if role else desktop.click)(*desktop.free_place(window))
    time.sleep(0.3)
    front = desktop.foreground_window()
    check(front and front.handle == window.handle,
          "the folder is not in front, but " + (front.describe() if front else "nothing"))
    if role:
        role.press_with_control("v")
    else:
        desktop.press("ctrl", "v")


def copy_in_explorer(path):
    """Copies a file or folder with Ctrl+C. Returns the window."""
    desktop.copy_text("something else")
    window = desktop.open_folder_of(path)
    for _ in range(3):
        # a click on a file that is selected already would be taken for the wish to rename it
        desktop.click(*desktop.free_place(window))
        desktop.click(*window.place_of(os.path.basename(path)))
        time.sleep(0.3)
        desktop.press("ctrl", "c")
        if desktop.wait_for(lambda: desktop.has_format("CF_HDROP"), 2):
            return window
    raise Failure("Explorer does not copy, there is %s on the clipboard; %s" %
                  (desktop.clipboard_formats(), desktop.keyboard()))


def copying(window, known):
    """The window in which Windows shows how far a paste into a folder is, or None."""
    found = [w for w in desktop.windows(visible=True) if w.process == window.process and
             w.handle not in known and w.kind in ("#32770", "OperationStatusWindow")]
    return found[0] if found else None


def close_windows(*kinds):
    for kind in kinds:
        for window in desktop.windows(kind):
            window.close()


def received_text(screen, text):
    return any(data and parse_contents(data).get(TEXT) == text.encode("utf-8")
               for data in list(screen.received.values()))


def write_file(folder, file):
    path = os.path.join(folder, file.path.replace("/", "\\"))
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as real:
        for number in range((file.size + file.BLOCK - 1) // file.BLOCK):
            real.write(file.block(number))
    return path


def offer_files(role, files, folders=()):
    """A user copies files on the other computer and comes here."""
    role.leave()
    role.other.file_requests.clear()
    contents = role.other.copy_files(files, folders)
    time.sleep(0.3)
    role.enter()
    check(desktop.wait_for(lambda: desktop.has_format("FileGroupDescriptorW"), 5),
          "the files are not on the clipboard, but %s" % desktop.clipboard_formats())
    return contents


# the tests

def text_from_there(role):
    """Text that is copied on the other computer can be pasted here at once"""
    delays = []
    for number in range(4):
        text = "copied there, %d: Gr\u00fc\u00dfe, \u4f60\u597d, \U0001f600\nsecond line" % number
        role.leave()
        role.other.copy_text(text)
        time.sleep(0.2)
        role.enter()
        begin = time.monotonic()
        check(desktop.wait_for_text(text.replace("\n", "\r\n"), 3),
              "there is %r instead of %r" % (desktop.clipboard_text(), text))
        delays.append(time.monotonic() - begin)
    took = ", ".join(milliseconds(delay) for delay in delays)
    check(max(delays) < 0.6, "it was here after " + took)
    return "it was here after " + took


def text_from_here(role):
    """Text that is copied here can be pasted on the other computer at once"""
    delays = []
    for number in range(6):
        text = "copied here, %d: Gr\u00fc\u00dfe, \u4f60\u597d, \U0001f600" % number
        desktop.copy_text(text)
        time.sleep(0.1)
        role.leave()
        begin = time.monotonic()
        check(role.other.wait(lambda: received_text(role.other, text), 3),
              "it has not arrived; offers: %s" % role.other.offers[-2:])
        delays.append(time.monotonic() - begin)
        role.enter()
    took = ", ".join(milliseconds(delay) for delay in delays)
    check(max(delays) < 0.6, "it was there after " + took)
    return "it was there after " + took


def text_from_a_program(role):
    """Text that is copied in Notepad can be pasted on the other computer"""
    text = "This was copied in Notepad at %f." % time.time()
    path = os.path.join(new_folder("notepad"), "note.txt")
    with open(path, "w") as file:
        file.write(text)
    desktop.run_as_user('notepad.exe "%s"' % path)
    window = desktop.wait_for(lambda: desktop.windows("Notepad", visible=True), 15)
    check(window, "Notepad does not start")
    time.sleep(1)
    desktop.click(*desktop.free_place(window[0]))
    desktop.press("ctrl", "a")
    desktop.press("ctrl", "c")
    time.sleep(0.2)
    role.leave()
    try:
        check(role.other.wait(lambda: received_text(role.other, text), 3),
              "it has not arrived; offers: %s" % role.other.offers[-2:])
    finally:
        role.enter()
        window[0].close()
    return ""


def crossing(role):
    """The mouse crosses between the computers without jumping"""
    width, height = desktop.screen_size()
    worst = 0
    for number in range(15):
        role.leave()
        x, y = role.other.position
        check(x < 200, "it arrives at %d, %d of the laptop instead of the left edge" % (x, y))
        # it stays there for a moment and is used
        for _ in range(number * 3):
            desktop.move_mouse(6)
            time.sleep(0.003)
        role.enter()
        time.sleep(0.05)
        x, y = desktop.mouse_position()
        check(x > width - 200, "it comes back at %d, %d instead of the right edge" % (x, y))
        worst = max(worst, abs(y - height // 2))
    return "15 times, it was off by %d pixels at most" % worst


def paste_large(role, window, folder, file, picture=None):
    """Pastes a large file and watches what the user sees meanwhile. Returns how long it took, until
    when Windows showed its progress, what it showed, and how late the mouse was."""
    path = os.path.join(folder, file.path)
    known = {w.handle for w in desktop.windows()}
    position = log_size()
    paste_into(window, role)
    pasted = time.monotonic()
    shown = None
    texts = []
    bar = []
    delays = []
    while True:
        now = time.monotonic() - pasted
        check(now < 60, "it is not here after a minute; windows: %s" % [
            w.describe() for w in desktop.windows(visible=True) if w.handle not in known])
        check(not window.hung(), "Explorer did not respond after %.1f s" % now)
        progress = copying(window, known)
        if progress:
            shown = now if shown is None else shown
            bar.append(progress.progress())
            if now > 2.5 and not texts:
                texts = [progress.title()] + progress.texts()
                if picture:
                    desktop.take_picture(os.path.join(RESULTS, picture))
        elif os.path.exists(path) and os.path.getsize(path) == file.size and \
                not desktop.in_use(path):
            break
        delays.append(role.mouse_delay())
        time.sleep(0.05)
    took = time.monotonic() - pasted
    check(file.is_same_as(path), "the file is damaged")
    log = [line for line in log_since(position) if " were read in " in line]
    return {"pasted": pasted, "took": took, "shown": shown, "texts": texts,
            "bar": [far for far in bar if far is not None], "path": path,
            "log": log[-1].split(": ", 1)[-1] if log else "no time in the log", "mouse":
            "the mouse was late by %s, %s at most" % (
                milliseconds(sorted(delays)[len(delays) // 2]), milliseconds(max(delays)))}


def large_file(role):
    """A large file is downloaded when it is pasted, and not before"""
    file = SimulatedFile("Large video.mp4", 600 * 1000 * 1000, 133500000000000000)
    folder = new_folder("large")
    # a window of Explorer that is open already looks at the clipboard
    window = desktop.open_folder(folder)
    offer_files(role, [file])
    time.sleep(6)
    check(not role.other.file_requests, "%d parts of it were downloaded before the paste" %
          len(role.other.file_requests))

    role.other.rate = CABLE
    begin = time.monotonic()
    seen = paste_large(role, window, folder, file, "large file %s.png" % role.name)
    requests = role.other.file_requests
    loaded = sum(length or file.size for _, _, _, _, length in requests)
    check(loaded <= file.size * 1.02, "%d bytes were downloaded for a file of %d" %
          (loaded, file.size))
    check(requests[0][0] >= begin, "the download began before the paste")
    changed = os.stat(seen["path"]).st_mtime_ns // 100 + 116444736000000000
    check(abs(changed - file.changed) < 20000000, "the date of the file is wrong: %d" % changed)
    check(seen["shown"] is not None, "Windows did not show how far it is")
    bar = seen["bar"]
    check(bar and bar[-1] >= bar[0] + 40, "the progress bar does not move: %s" % bar)
    return ("nothing was downloaded in the 6 s before the paste, the first data was asked for %s "
            "after Ctrl+V, 600 MB took %.1f s over a cable that takes 6 s, Windows showed its "
            "progress after %.1f s (%s; %s %%), and %s (%s)" % (
                milliseconds(requests[0][0] - seen["pasted"]), seen["took"], seen["shown"],
                " | ".join(seen["texts"]), bar if len(bar) < 9 else bar[::len(bar) // 8],
                seen["mouse"], seen["log"]))


def fast_network(role):
    """Pasting a large file keeps up with a fast network"""
    file = SimulatedFile("Backup.vhdx", 1000 * 1000 * 1000)
    folder = new_folder("fast")
    window = desktop.open_folder(folder)
    offer_files(role, [file])
    seen = paste_large(role, window, folder, file)
    return "1 GB took %.1f s, that is %.0f MB/s, and %s (%s)" % (
        seen["took"], file.size / seen["took"] / 1e6, seen["mouse"], seen["log"])


def paste_goes_on(role):
    """A paste goes on while the user works on the other computer and copies something else"""
    files = [SimulatedFile("Videos/one.mp4", 500 * 1000 * 1000),
             SimulatedFile("Videos/two.mp4", 200 * 1000 * 1000),
             SimulatedFile("Videos/more/three.mp4", 100 * 1000 * 1000),
             SimulatedFile("Videos/more/list.txt", 17)]
    folder = new_folder("goes on")
    paths = [os.path.join(folder, file.path.replace("/", "\\")) for file in files]
    window = desktop.open_folder(folder)
    offer_files(role, files, ["Videos", "Videos/more"])
    role.other.rate = CABLE
    paste_into(window, role)
    check(role.other.wait(lambda: len(role.other.file_requests) > 50, 20),
          "the paste does not start")

    role.leave()
    there = "copied there during the paste"
    role.other.copy_text(there)
    time.sleep(0.2)
    role.enter()
    begin = time.monotonic()
    check(desktop.wait_for_text(there, 3),
          "the text from there is not here, but %s" % desktop.clipboard_formats())
    delay = time.monotonic() - begin
    here = "copied here during the paste"
    desktop.copy_text(here)
    time.sleep(0.1)
    role.leave()
    check(role.other.wait(lambda: received_text(role.other, here), 3),
          "the text from here is not there")
    role.enter()
    check(not os.path.exists(paths[1]), "the first file had arrived before all of this was done")

    def ended():
        check(not window.hung(), "Explorer does not respond")
        return all(os.path.exists(path) and not desktop.in_use(path) for path in paths)
    check(desktop.wait_for(ended, 40), "only these are here: %s" % [
        file.path for file, path in zip(files, paths) if os.path.exists(path)])
    for file, path in zip(files, paths):
        check(file.is_same_as(path), "%s is damaged" % file.path)
    return ("the text from there was here after %s, and all files of the folder came after that" %
            milliseconds(delay))


def cancelled(role):
    """A user can cancel a paste, and then nothing goes on in the background"""
    file = SimulatedFile("Too large.iso", 3000 * 1000 * 1000)
    folder = new_folder("cancelled")
    path = os.path.join(folder, file.path)
    window = desktop.open_folder(folder)
    offer_files(role, [file])
    role.other.rate = CABLE
    known = {w.handle for w in desktop.windows()}
    paste_into(window, role)
    progress = desktop.wait_for(lambda: copying(window, known), 20)
    check(progress, "Windows does not show how far it is")
    time.sleep(1)
    buttons = [child for child in progress.children() if
               child.text().replace("&", "") == "Cancel"]
    check(buttons, "it cannot be cancelled: %s" % progress.texts())
    left, top, right, bottom = buttons[0].rectangle()
    role.click((left + right) // 2, (top + bottom) // 2)
    begin = time.monotonic()
    check(desktop.wait_for(lambda: copying(window, known) is None, 10),
          "the window stays: %s" % progress.texts())
    took = time.monotonic() - begin
    time.sleep(1)
    asked = len(role.other.file_requests)
    time.sleep(2)
    check(len(role.other.file_requests) == asked, "the download goes on")
    check(not window.hung(), "Explorer does not respond")
    check(not os.path.exists(path), "an incomplete file is left behind")
    return "the window was gone %.1f s after the click, and so was the incomplete file" % took


def small_files(role):
    """Small files are fetched ahead, so that pasting them does not have to wait"""
    files = [SimulatedFile("Trip/beach.jpg", 2500000), SimulatedFile("Trip/more/list.txt", 11),
             SimulatedFile("Letter.docx", 40000), SimulatedFile("empty.txt", 0)]
    size = sum(file.size for file in files)
    folder = new_folder("small")
    window = desktop.open_folder(folder)
    offer_files(role, files, ["Trip", "Trip/more"])
    requests = role.other.file_requests
    check(role.other.wait(lambda: sum(r[4] or 0 for r in requests) >= size, 5),
          "only %s were asked for" % [r[2:] for r in requests])
    time.sleep(0.5)

    # all of it is here: even without the other computer it can be pasted
    asked = len(requests)
    role.other.disconnect()
    try:
        begin = time.monotonic()
        paste_into(window)
        paths = [os.path.join(folder, file.path.replace("/", "\\")) for file in files]
        check(desktop.wait_for(lambda: all(os.path.exists(p) and not desktop.in_use(p)
                                           for p in paths), 10, 0.01),
              "these are here after 10 s: %s" % [p for p in paths if os.path.exists(p)])
        took = time.monotonic() - begin
        for file, path in zip(files, paths):
            check(file.is_same_as(path), "%s is damaged" % file.path)
        check(len(requests) == asked, "they were downloaded again")
    finally:
        role.reconnect()
    return "4 files in 2 folders were pasted in %.1f s, without the other computer" % took


def lost_connection(role):
    """A paste ends when the connection is lost, and Explorer goes on"""
    file = SimulatedFile("Backup.zip", 3000 * 1000 * 1000)
    folder = new_folder("lost")
    path = os.path.join(folder, file.path)
    window = desktop.open_folder(folder)
    offer_files(role, [file])
    role.other.rate = CABLE
    known = {w.handle for w in desktop.windows()}
    paste_into(window, role)
    check(role.other.wait(lambda: len(role.other.file_requests) > 100, 20),
          "the paste does not start")
    role.other.disconnect()
    begin = time.monotonic()

    def message():
        check(not window.hung(), "Explorer does not respond")
        return [w for w in desktop.windows(visible=True) if w.handle not in known and
                re.search("rror|nterrupt", w.title())]
    try:
        messages = desktop.wait_for(message, 25)
        took = time.monotonic() - begin
        check(messages, "Explorer says nothing; windows: %s" % [
            w.describe() for w in desktop.windows(visible=True) if w.handle not in known])
        said = messages[0].title()
        desktop.take_picture(os.path.join(RESULTS, "lost connection %s.png" % role.name))
        time.sleep(2)
        messages[0].close()
        check(desktop.wait_for(lambda: not os.path.exists(path), 10),
              "an incomplete file is left behind")
    finally:
        role.reconnect()
    held = desktop.held_keys()
    check(not held, "keys stay pressed: %s" % held)
    return "Explorer said '%s' after %.1f s" % (said, took)


def files_from_here(role):
    """Files that are copied in Explorer go to the other computer when it asks for them"""
    source = new_folder("from here")
    files = [SimulatedFile("Holiday/film.mp4", 200 * 1000 * 1000),
             SimulatedFile("Holiday/notes/plan.txt", 1234)]
    for file in files:
        write_file(source, file)
    known = len(role.other.offers)
    role.other.parts.clear()
    copy_in_explorer(os.path.join(source, "Holiday"))
    time.sleep(0.3)
    role.leave()
    try:
        offer = role.other.wait(lambda: [o for o in role.other.offers[known:] if
                                         o["formats"] >> FILES & 1], 5)
        check(offer, "the files are not offered: %s" % role.other.offers[known:])
        wanted = offer[0]["hash"]
        data = role.other.wait(lambda: role.other.received.get(wanted), 3)
        check(data, "the list of the files has not arrived")
        entries = parse_files(parse_contents(data)[FILES])
        check(sorted(entries, key=lambda e: e[0]) == [
            ("Holiday", None), ("Holiday/film.mp4", files[0].size), ("Holiday/notes", None),
            ("Holiday/notes/plan.txt", files[1].size)], "the list is wrong: %s" % entries)
        time.sleep(1)
        check(not role.other.parts, "they were sent before they were asked for")
        took = None
        for file in files:
            begin = time.monotonic()
            pieces = []
            index = [path for path, _ in entries].index(file.path)
            arrived = role.other.fetch_file(wanted, index, file.size, pieces.append, 30)
            check(arrived == file.size, "only %d bytes of %s have arrived" % (arrived, file.path))
            position = 0
            for piece in pieces:
                check(piece == file.read(position, len(piece)), "%s is damaged" % file.path)
                position += len(piece)
            took = took or time.monotonic() - begin
            # the files that follow are still wanted then
            desktop.copy_text("something else")
            time.sleep(0.5)
    finally:
        role.enter()
    return "a file of 200 MB went over in %.1f s, another one after something else was copied" % took


def mouse_beside_a_file(role):
    """The mouse keeps up on the laptop while a large file goes there over a slow network"""
    file = SimulatedFile("Concert.mp4", 200 * 1000 * 1000)
    source = new_folder("slow")
    write_file(source, file)
    role.other.disconnect()
    # a real network holds little of what is on its way, unlike Windows within one computer
    role.reconnect(buffer=32 * 1024)
    known = len(role.other.offers)
    copy_in_explorer(os.path.join(source, file.path))
    time.sleep(0.3)
    role.leave()
    step = 4

    def delays(seconds):
        nonlocal step
        found = []
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            step = -step
            before = role.other.position
            begin = time.perf_counter()
            # up and down, as the edge to the PC is close
            desktop.move_mouse(0, step)
            check(role.other.wait(lambda: role.other.position != before, 3),
                  "the mouse does not move on the laptop")
            found.append(time.perf_counter() - begin)
            time.sleep(0.02)
        found.sort()
        return "%s, %s at most" % (milliseconds(found[len(found) // 2]), milliseconds(found[-1]))
    try:
        offer = role.other.wait(lambda: [o for o in role.other.offers[known:] if
                                         o["formats"] >> FILES & 1], 5)
        check(offer, "the file is not offered: %s" % role.other.offers[known:])
        facts = ["without a file it was late by " + delays(0.5)]
        for megabytes in (100, 30, 5):
            speed = megabytes * 1000 * 1000
            role.other.slow_down(speed)
            amount = min(file.size, speed * 2)
            arrived = []
            fetch = threading.Thread(target=role.other.fetch_file, args=(
                offer[0]["hash"], 0, amount, lambda data: arrived.append(len(data)), 20))
            begin = time.monotonic()
            fetch.start()
            time.sleep(0.3)
            late = delays(1.2)
            fetch.join()
            facts.append("at %d MB/s (%.0f were reached) by %s" % (
                megabytes, sum(arrived) / 1e6 / (time.monotonic() - begin), late))
            check(sum(arrived) == amount, "only %d bytes have arrived" % sum(arrived))
    finally:
        role.other.slow_down(None)
        role.enter()
        role.other.disconnect()
        role.reconnect()
    return "; ".join(facts)


def window_keeps_the_address(role):
    """The InputLeap window connects, and remembers the address even if the PC is turned off"""
    program = os.path.join(PROGRAMS, "input-leap.exe")
    for name, kind, value in (
            ("wizardLastRun", "REG_DWORD", "9"), ("startedBefore", "REG_SZ", "true"),
            ("language", "REG_SZ", "en"), ("autoConfig", "REG_SZ", "false"),
            ("autoConfigPrompted", "REG_SZ", "true"), ("screenName", "REG_SZ", THIS),
            ("groupClientChecked", "REG_SZ", "true"), ("groupServerChecked", "REG_SZ", "false")):
        run("reg", "add", SETTINGS, "/v", name, "/t", kind, "/d", value, "/f")

    def open_window():
        desktop.run_as_user('"%s"' % program)
        found = desktop.wait_for(lambda: [w for w in desktop.windows(visible=True) if
                                          w.kind.startswith("Qt") and "InputLeap" in w.title()], 30)
        check(found, "the window does not open")
        time.sleep(1)
        return found[0]

    def turn_off():
        # nothing can be saved anymore then
        run("taskkill", "/f", "/im", "input-leap.exe")

    tell_service([])
    role.other.disconnect()
    try:
        window = open_window()
        address = "127.0.0.1"
        window.type_into("m_pLineEditHostname", address)
        check(window.read_from("m_pLineEditHostname") == address, "cannot type the address")
        begin = time.monotonic()
        said = window.push("m_pButtonToggleStart")
        check(role.other.wait(lambda: role.other.ready, 30),
              "no connection to the address that was typed; %s" % said)
        took = time.monotonic() - begin
        turn_off()
        kept = open_window().read_from("m_pLineEditHostname")
        check(kept == address, "the address is '%s' after that" % kept)
    finally:
        desktop.take_picture(os.path.join(RESULTS, "InputLeap window.png"))
        time.sleep(3)
        run("taskkill", "/f", "/im", "input-leap.exe", may_fail=True)
    return "connected %.1f s after Start, and the address was still there" % took


def service_restart(role):
    """After a restart InputLeap works before its window is opened"""
    role.other.disconnect()
    run("net", "stop", "InputLeap")
    for name in ("input-leaps.exe", HELPER):
        check(desktop.wait_for(lambda: not desktop.processes(name), 3, 0.2),
              "%s is left behind" % name)
    begin = time.monotonic()
    run("net", "start", "InputLeap")
    role.reconnect()
    return "the laptop was connected %.1f s after the service started" % (time.monotonic() - begin)


def crash(role):
    """InputLeap is started again after it has been killed, and nothing is left behind"""
    helpers = desktop.processes(HELPER)
    check(len(helpers) == 1, "there are %d clipboard helpers" % len(helpers))
    begin = time.monotonic()
    run("taskkill", "/f", "/im", role.program)
    check(role.other.wait(lambda: not role.other.ready, 5), "the connection does not end")
    role.reconnect()
    took = time.monotonic() - begin

    def only_new():
        now = desktop.processes(HELPER)
        return len(now) == 1 and now != helpers
    check(desktop.wait_for(only_new, 10, 0.3), "these clipboard helpers run: %s, before it was %s" %
          (desktop.processes(HELPER), helpers))
    return "connected again after %.1f s" % took


def update(role):
    """A newer version can be installed while InputLeap runs, and then it works again"""
    begin = time.monotonic()
    install(INSTALLER)
    role.reconnect()
    took = time.monotonic() - begin
    return "the laptop was connected again after %.0f s; %s" % (took, text_from_there(role))


def replace_older(role, older):
    """An older version is replaced while it runs"""
    def programs():
        found = {}
        for name in (role.program, HELPER, "input-leapd.exe", "input-leap.exe"):
            with open(os.path.join(PROGRAMS, name), "rb") as file:
                found[name] = hashlib.sha256(file.read()).hexdigest()
        return found

    install(older)
    role.start()
    before = programs()
    begin = time.monotonic()
    install(INSTALLER)
    role.reconnect()
    took = time.monotonic() - begin
    after = programs()
    same = [name for name in before if before[name] == after[name]]
    check(not same, "these are still the old ones: %s" % same)
    for name in (role.program, HELPER, "input-leapd.exe"):
        check(desktop.wait_for(lambda: len(desktop.processes(name)) == 1, 5, 0.3),
              "%s runs %d times" % (name, len(desktop.processes(name))))
    return "the laptop was connected again after %.0f s; %s; %s" % (
        took, text_from_there(role), text_from_here(role))


def sign_in_screen(role):
    """After a restart InputLeap works at the sign-in screen, before anybody has signed in"""
    role.other.disconnect()
    run("net", "stop", "InputLeap")
    run("reg", "add", WINLOGON, "/v", "AutoAdminLogon", "/t", "REG_SZ", "/d", "0", "/f")
    run(os.path.join(os.environ["SystemRoot"], "System32", "tsdiscon.exe"))

    def nobody_there():
        screen = desktop.console_session()
        return screen not in (desktop.session(), 0xFFFFFFFF) and \
            any(session == screen for _, session in desktop.processes("LogonUI.exe"))
    shown = desktop.wait_for(nobody_there, 30, 0.5)
    begin = time.monotonic()
    run("net", "start", "InputLeap")
    role.reconnect()
    if not shown:
        raise NotPossible("the sign-in screen does not appear: %s" % desktop.describe())
    took = time.monotonic() - begin
    where = [session for _, session in desktop.processes("input-leaps.exe")]
    check(where == [desktop.console_session()],
          "the server runs in %s, the sign-in screen is %d" % (where, desktop.console_session()))
    return "the laptop was connected %.1f s after the service started" % took


def signed_in(role):
    """Copying works after the user has signed in"""
    if desktop.console_session() == desktop.session():
        raise NotPossible("the user was there all the time")
    # only Windows itself may put the user's session on the screen without the password
    run("schtasks", "/create", "/tn", "sign in", "/ru", "SYSTEM", "/sc", "once", "/st", "00:00",
        "/tr", "tscon.exe %d /dest:console" % desktop.session(), "/f")
    run("schtasks", "/run", "/tn", "sign in")
    check(desktop.wait_for(lambda: desktop.console_session() == desktop.session(), 20, 0.2),
          "the user is not back: %s" % desktop.describe())
    time.sleep(3)
    role.reconnect()
    return "%s; %s" % (text_from_there(role), text_from_here(role))


# all together

def log_size():
    try:
        return os.path.getsize(os.path.join(LOGS, "input-leap.log"))
    except OSError:
        return 0


def log_since(position):
    try:
        with open(os.path.join(LOGS, "input-leap.log"), encoding="utf-8", errors="replace") as file:
            # a new file is started when it has become too long
            file.seek(position if position <= log_size() else 0)
            lines = [line for line in file.read().splitlines() if line]
    except OSError as error:
        return ["no log: %s" % error]
    # "[2027-01-01T00:41:38] DEBUG: text" without what is always the same
    return [line[15:20] + line[21:].replace(" DEBUG:", "") if line.startswith("[") else line
            for line in lines]


# GitHub keeps about 4000 characters
ANNOTATION_SIZE = 3800


def annotate(kind, title, lines):
    """Shows lines next to the build. Its log can only be read after signing in."""
    text = ""
    for line in lines:
        line = line.replace("%", "%25").replace("\r", "").replace("\n", "%0A")[:ANNOTATION_SIZE]
        if len(text) + len(line) > ANNOTATION_SIZE:
            print("::%s title=%s::%s" % (kind, title, text), flush=True)
            text = ""
        text += ("%0A" if text else "") + line
    print("::%s title=%s::%s" % (kind, title, text), flush=True)


def what_is_there():
    """What a reader has to know about the desktop after a test has failed."""
    lines = ["mouse at %s" % (desktop.mouse_position(),)]
    try:
        lines.append("clipboard: %s" % ", ".join(desktop.clipboard_formats()))
    except OSError as error:
        lines.append(str(error))
    front = desktop.foreground_window()
    lines.append("in front: %s" % (front.describe() if front else "nothing"))
    lines += [window.describe() for window in desktop.windows(visible=True)
              if window.title() and window.kind != "Progman"]
    return lines


def install(installer):
    begin = time.monotonic()
    run(installer, "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART", "/SP-",
        "/LOG=" + os.path.join(RESULTS, "installer.log"), seconds=300)
    check(desktop.wait_for(lambda: "RUNNING" in run("sc", "query", "InputLeap"), 15, 0.2),
          "the service does not run")
    return "it took %.0f s" % (time.monotonic() - begin)


class Tests:
    def __init__(self):
        self.lines = []
        self.failures = []
        self.count = 0
        self.skipped = 0

    def run(self, title, test, *arguments):
        """Runs a test and returns whether it went well."""
        self.count += 1
        print("[ RUN      ] " + title, flush=True)
        begin = time.monotonic()
        position = log_size()
        try:
            facts = test(*arguments)
            line = "OK      %s (%.0f s)%s" % (title, time.monotonic() - begin,
                                              ": " + facts if facts else "")
            self.lines.append(line)
            print(line, flush=True)
            return True
        except NotPossible as error:
            self.skipped += 1
            line = "SKIPPED %s (%.0f s): %s" % (title, time.monotonic() - begin, error)
            self.lines.append(line)
            print(line, flush=True)
            return True
        except Exception as error:
            desktop.take_picture(os.path.join(RESULTS, "failed %d.png" % self.count))
            text = str(error) if isinstance(error, Failure) else traceback.format_exc()
            line = "FAILED  %s (%.0f s): %s" % (title, time.monotonic() - begin, text)
            self.lines.append(line)
            print(line, flush=True)
            found = [text, "--- desktop ---"] + what_is_there() + ["--- log of InputLeap ---"]
            # the end of the log is the interesting part
            space = ANNOTATION_SIZE - sum(len(part) + 3 for part in found)
            log = []
            for entry in reversed(log_since(position)):
                space -= len(entry) + 3
                if space < 0:
                    break
                log.insert(0, entry)
            self.failures.append((title, found + log))
            return False

    def run_all(self, role, tests):
        for test in tests:
            title = "%s, %s" % (test.__doc__.splitlines()[0], role.name)
            if not self.run(title, test, role):
                close_windows("#32770", "OperationStatusWindow", "Notepad")
            role.other.rate = None
            close_windows("CabinetWClass")
            self.recover(role)

    def recover(self, role):
        """The next test begins with a connection and with the mouse on this computer."""
        try:
            if not role.other.ready:
                role.reconnect()
            role.enter()
        except Exception:
            print(traceback.format_exc(), flush=True)

    def report(self):
        annotate("notice", "Installed program: %d of %d tests passed" % (
            self.count - len(self.failures) - self.skipped, self.count), self.lines)
        for title, lines in self.failures[:5]:
            annotate("error", title.replace(",", ""), lines)
        return 1 if self.failures else 0


BOTH_WAYS = [text_from_there, text_from_here, text_from_a_program, large_file, fast_network,
             paste_goes_on, cancelled, small_files, lost_connection, files_from_here,
             text_from_there, text_from_here]


def main():
    os.makedirs(WORK, exist_ok=True)
    annotate("notice", "Computer", desktop.describe())
    desktop.clear_desktop()
    desktop.show_ribbon()

    tests = Tests()
    try:
        if not tests.run("The tests can use the mouse and the keyboard", desktop.start_hands):
            return tests.report()
        make_certificate(os.path.join(PROFILE, "SSL", "InputLeap.pem"))
        others = os.path.join(WORK, "other.pem")
        make_certificate(others)
        trust(others)

        if OLDER:
            pc = AsPc()
            if tests.run("An older version is replaced while it runs, and the new one works at once",
                         replace_older, pc, OLDER):
                tests.recover(pc)
                pc.stop()
        if not tests.run("The installer installs and starts the service", install, INSTALLER):
            return tests.report()

        laptop = AsLaptop(others)
        if tests.run("This computer connects to a PC", laptop.start):
            tests.recover(laptop)
            tests.run_all(laptop, BOTH_WAYS + [crash, text_from_there, window_keeps_the_address])
        laptop.stop()

        pc = AsPc()
        if tests.run("A laptop connects to this computer", pc.start):
            tests.run_all(pc, [crossing] + BOTH_WAYS + [
                mouse_beside_a_file, crash, text_from_there, service_restart, text_from_here,
                update, sign_in_screen, signed_in])
    finally:
        for name in ("input-leap.log", "input-leapd.log"):
            if os.path.exists(os.path.join(LOGS, name)):
                shutil.copy(os.path.join(LOGS, name), RESULTS)
    return tests.report()


if __name__ == "__main__":
    if os.environ.get("GITHUB_ACTIONS") != "true":
        sys.exit("This takes over the mouse, the clipboard and InputLeap of the computer, so it only "
                 "runs on a build machine.")
    INSTALLER = os.path.abspath(sys.argv[1])
    RESULTS = os.path.abspath(sys.argv[2])
    OLDER = os.path.abspath(sys.argv[3]) if len(sys.argv) > 3 and sys.argv[3] else None
    os.makedirs(RESULTS, exist_ok=True)
    sys.exit(main())
