"""Another computer with InputLeap, simulated.

It speaks InputLeap's protocol over a real connection, see src/lib/inputleap/protocol_types.h, but
its mouse, its clipboard and its files are made up. SimulatedLaptop connects to an InputLeap server,
SimulatedDesktop is a server that an InputLeap client connects to.
"""

import os
import queue
import select
import socket
import ssl
import struct
import threading
import time

# clipboard formats, see IClipboard::EFormat
TEXT = 0
FILES = 7
FILE_TIMES = 8

# see clipboard_types.h
CAPABILITIES = 0x1F
OFFER_DATA_FOLLOWS = 1
OFFER_FILE_PARTS = 2
EAGER_SIZE = 1024 * 1024
CLIPBOARDS = (0, 1)

DATA_START, DATA_CHUNK, DATA_END = 1, 2, 3
CHUNK_SIZE = 64 * 1024
ENCODING_NONE, ENCODING_UNAVAILABLE = 0, 255

KEEP_ALIVE_SECONDS = 3


def _option(name):
    return struct.unpack(">I", name)[0]


# what the clipboard holds

def contents_hash(data):
    """The same as MarshalledClipboard::compute_hash()."""
    mask = (1 << 64) - 1
    golden = 0x9E3779B97F4A7C15

    def mix(x):
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9 & mask
        x = (x ^ (x >> 27)) * 0x94D049BB133111EB & mask
        return x ^ (x >> 31)

    def add(result, word):
        x = result ^ mix(word)
        return ((x << 29 | x >> 35) & mask) * golden & mask

    result = golden ^ mix(len(data))
    whole = len(data) // 8 * 8
    for (word,) in struct.iter_unpack("<Q", data[:whole]):
        result = add(result, word)
    return mix(add(result, int.from_bytes(data[whole:], "little") ^ 0x5851F42D4C957F2D))


class SimulatedFile:
    """A file whose contents are calculated, so that it can be as large as needed."""

    BLOCK = 1024 * 1024
    _random = os.urandom(BLOCK) * 2

    def __init__(self, path, size, changed=0):
        self.path = path
        self.size = size
        # in units of 100 ns since 1601, as Windows counts
        self.changed = changed

    def block(self, number):
        return self.read(number * self.BLOCK, self.BLOCK)

    def read(self, offset, length):
        pieces = []
        end = min(offset + length, self.size)
        while offset < end:
            number, place = divmod(offset, self.BLOCK)
            size = min(end - offset, self.BLOCK - place)
            # every block is different, so that it is noticed if one is at the wrong place
            begin = (number * 4099 + len(self.path) * 17) % self.BLOCK + place
            pieces.append(self._random[begin:begin + size])
            offset += size
        return pieces[0] if len(pieces) == 1 else b"".join(pieces)

    def is_same_as(self, path):
        """Compares a real file with this one."""
        if os.path.getsize(path) != self.size:
            return False
        with open(path, "rb") as real:
            for number in range((self.size + self.BLOCK - 1) // self.BLOCK):
                if real.read(self.BLOCK) != self.block(number):
                    return False
        return True


class Contents:
    """Contents of a clipboard: the data of each format, and the files that they list."""

    def __init__(self, formats, files=()):
        self.formats = sum(1 << number for number in formats)
        self.files = list(files)
        self.data = struct.pack(">I", len(formats)) + b"".join(
            struct.pack(">II", number, len(data)) + data
            for number, data in sorted(formats.items()))
        self.hash = contents_hash(self.data)

    @staticmethod
    def of_text(text):
        return Contents({TEXT: text.encode("utf-8")})

    @staticmethod
    def of_files(files, folders=()):
        """Lists the files, without what is in them. The folders come first, as in Explorer."""
        entries = [(1, folder, 0) for folder in folders]
        entries += [(0, file.path, file.size) for file in files]
        listing = b"ILFL" + struct.pack(">II", 2, len(entries))
        for kind, path, size in entries:
            encoded = path.encode("utf-8")
            listing += struct.pack(">BI", kind, len(encoded)) + encoded
            listing += struct.pack(">QQ", size, 0)
        in_order = [None] * len(folders) + list(files)
        times = b"".join(struct.pack(">Q", file.changed if file else 0) for file in in_order)
        return Contents({FILES: listing, FILE_TIMES: times}, in_order)


def parse_contents(data):
    """Returns the data of each format."""
    count, = struct.unpack_from(">I", data)
    formats = {}
    position = 4
    for _ in range(count):
        number, size = struct.unpack_from(">II", data, position)
        position += 8
        formats[number] = data[position:position + size]
        position += size
    return formats


def parse_files(listing):
    """Returns the path and the size of everything in a list of files. A folder has no size."""
    count, = struct.unpack_from(">I", listing, 8)
    entries = []
    position = 12
    for _ in range(count):
        kind, length = struct.unpack_from(">BI", listing, position)
        position += 5
        path = listing[position:position + length].decode("utf-8")
        position += length
        size, _ = struct.unpack_from(">QQ", listing, position)
        position += 16
        entries.append((path, None if kind else size))
    return entries


# the connection

class Link:
    """Sends and receives messages. In front of each goes its length."""

    WAIT = (BlockingIOError, ssl.SSLWantReadError, ssl.SSLWantWriteError)

    def __init__(self, connection):
        connection.setblocking(False)
        self._connection = connection
        # bytes per second that arrive at most, or None
        self.speed = None
        self._arrived_at = 0
        # an encrypted connection can only be used by one thread at a time
        self._use = threading.Lock()
        self._turn = threading.Lock()
        self._received = bytearray()

    def send(self, *message):
        """Sends a message, which may consist of several parts."""
        data = memoryview(b"".join((struct.pack(">I", sum(map(len, message))),) + message))
        with self._turn:
            while data:
                with self._use:
                    try:
                        sent = self._connection.send(data)
                    except self.WAIT:
                        sent = 0
                data = data[sent:]
                if not sent:
                    select.select([], [self._connection], [], 0.05)

    def receive(self):
        """Returns the next message, or None once the connection has ended."""
        while True:
            if len(self._received) >= 4:
                end = 4 + int.from_bytes(self._received[:4], "big")
                if len(self._received) >= end:
                    message = bytes(self._received[4:end])
                    del self._received[:end]
                    return message
            try:
                with self._use:
                    try:
                        data = self._connection.recv(8 * 1024 if self.speed else 256 * 1024)
                    except self.WAIT:
                        data = None
                if data is None:
                    select.select([self._connection], [], [], 0.05)
                elif not data:
                    return None
                else:
                    self._received += data
                    self._take_time(len(data))
            except (OSError, ValueError):
                return None

    def _take_time(self, size):
        if self.speed:
            now = time.monotonic()
            self._arrived_at = max(self._arrived_at, now - 0.01) + size / self.speed
            # Windows cannot wait for much less than that
            if self._arrived_at - now > 0.002:
                time.sleep(self._arrived_at - now)

    def close(self):
        """Ends the connection at once, as if the cable had been pulled out."""
        try:
            self._connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                                        struct.pack("hh", 1, 0))
        except OSError:
            pass
        self._connection.close()


class SimulatedScreen:
    """What both kinds of computers do: they share their clipboard and keep notes of what the other
    one asks for."""

    def __init__(self, name):
        self.name = name
        self.changed = threading.Condition()
        self.ready = False
        self.sequence = 0
        # bytes per second that the connection can take, or None
        self.rate = None
        # what was copied here, by hash, and the last of it
        self.copied = {}
        self.latest = None
        # what the other screen has offered: dictionaries with the fields of the message
        self.offers = []
        # contents of the other screen, by hash, and parts of its files, by hash, index, and offset
        self.received = {}
        self.parts = {}
        # when the other screen asked for what: (time, hash) and (time, hash, index, offset, length)
        self.contents_requests = []
        self.file_requests = []
        # when it grabbed the clipboard
        self.grabs = []
        self._link = None
        self._transfer = None
        self._outgoing = None
        self._free_at = 0

    # the connection

    def start(self, connection):
        link = Link(connection)
        outgoing = queue.Queue()
        with self.changed:
            self._link = link
            self._outgoing = outgoing
            self._transfer = None
            self.ready = False
        threading.Thread(target=self._receive, args=(link, outgoing), daemon=True).start()
        threading.Thread(target=self._send_queued, args=(link, outgoing), daemon=True).start()

    def connected(self):
        return self._link is not None

    def slow_down(self, speed):
        """Lets only so many bytes per second arrive, or as many as possible if it is None."""
        link = self._link
        if link:
            link.speed = speed

    def disconnect(self):
        """Loses the connection."""
        with self.changed:
            link, self._link = self._link, None
            self.ready = False
            self._on_disconnected()
        if link:
            link.close()

    def _receive(self, link, outgoing):
        while True:
            message = link.receive()
            if message is None:
                break
            code = message[:4]
            handler = getattr(self, "_on_" + code.decode("ascii", "replace"), None)
            with self.changed:
                if handler:
                    handler(message[4:])
                self.changed.notify_all()
        outgoing.put(None)
        with self.changed:
            # there may be a new connection already
            if self._link is link or self._link is None:
                self._link = None
                self.ready = False
                self._on_disconnected()
            self.changed.notify_all()

    def _on_disconnected(self):
        pass

    def send(self, code, layout="", *values):
        link = self._link
        if link is None:
            raise ConnectionError("%s is not connected" % self.name)
        link.send(code + struct.pack(">" + layout, *values))

    def wait(self, condition, seconds):
        """Waits until the condition holds and returns its value, or the last one if time is up."""
        end = time.monotonic() + seconds
        with self.changed:
            while True:
                value = condition()
                left = end - time.monotonic()
                if value or left <= 0:
                    return value
                self.changed.wait(left)

    def _on_CALV(self, _):
        self.send(b"CALV")

    def _on_CBYE(self, _):
        self._link.close()

    # the clipboard of this screen

    def copy(self, contents):
        """A user copies something here."""
        with self.changed:
            self.copied[contents.hash] = contents
            self.latest = contents
        for number in CLIPBOARDS:
            self.send(b"CCLP", "BI", number, self.sequence)
        return contents

    def copy_text(self, text):
        return self.copy(Contents.of_text(text))

    def copy_files(self, files, folders=()):
        return self.copy(Contents.of_files(files, folders))

    def offer(self, contents):
        """Tells the other screen what is on the clipboard here. Small contents follow."""
        for number in CLIPBOARDS:
            flags = OFFER_FILE_PARTS if contents.files else 0
            push = number == 0 and len(contents.data) <= EAGER_SIZE
            if push:
                flags |= OFFER_DATA_FOLLOWS
            self.send(b"DCOF", "BIIIIII", number, self.sequence, flags, contents.formats,
                      len(contents.data), contents.hash >> 32, contents.hash & 0xFFFFFFFF)
            if push:
                self._queue_contents(number, contents)

    def _queue_contents(self, number, contents):
        header = "1 %d %d %d %016x" % (ENCODING_NONE, len(contents.data), len(contents.data),
                                       contents.hash)
        self._outgoing.put((number, header, lambda offset, length:
                            contents.data[offset:offset + length], len(contents.data)))

    def _on_QCLD(self, body):
        number, high, low = struct.unpack(">BII", body)
        wanted = high << 32 | low
        self.contents_requests.append((time.monotonic(), wanted))
        if wanted in self.copied:
            self._queue_contents(number, self.copied[wanted])
        else:
            self._outgoing.put((number, "1 %d 0 0 %016x" % (ENCODING_UNAVAILABLE, wanted), None, 0))

    def _on_QCLP(self, body):
        number, high, low, index, offset_high, offset_low, length = struct.unpack(">BIIIIII", body)
        wanted = high << 32 | low
        offset = offset_high << 32 | offset_low
        self.file_requests.append((time.monotonic(), wanted, index, offset, length))
        contents = self.copied.get(wanted)
        file = contents.files[index] if contents and index < len(contents.files) else None
        if file is None or offset + length > file.size:
            header = "3 %d 0 %d %016x %d %d" % (ENCODING_UNAVAILABLE, length, wanted, index, offset)
            self._outgoing.put((number, header, None, 0))
            return
        header = "3 %d %d %d %016x %d %d" % (ENCODING_NONE, length, length, wanted, index, offset)
        self._outgoing.put((number, header, lambda begin, size:
                            file.read(offset + begin, min(size, length - begin)), length))

    def _on_QCLF(self, body):
        # the way of older versions: the whole file at once
        _, high, low, index, _, _ = struct.unpack(">BIIIII", body)
        self.file_requests.append((time.monotonic(), high << 32 | low, index, 0, None))

    def _send_queued(self, link, outgoing):
        # one after the other, without holding up what the mouse does
        while True:
            transfer = outgoing.get()
            if transfer is None:
                return
            number, header, read, size = transfer
            try:
                self._send_chunk(link, number, DATA_START, header.encode("ascii"))
                for offset in range(0, size, CHUNK_SIZE):
                    self._send_chunk(link, number, DATA_CHUNK, read(offset, CHUNK_SIZE))
                self._send_chunk(link, number, DATA_END, b"")
            except (OSError, ValueError):
                return

    def _send_chunk(self, link, number, mark, data):
        if self.rate:
            now = time.monotonic()
            # waiting takes a little longer than asked for, which is made up for
            self._free_at = max(self._free_at, now - 0.05) + len(data) / self.rate
            if self._free_at - now > 0.02:
                time.sleep(self._free_at - now)
        link.send(b"DCLZ" + struct.pack(">BIBI", number, self.sequence, mark, len(data)), data)

    # the clipboard of the other screen

    def _on_CCLP(self, body):
        number, _ = struct.unpack(">BI", body)
        if number == 0:
            self.grabs.append(time.monotonic())

    def _on_DCOF(self, body):
        number, sequence, flags, formats, size, high, low = struct.unpack(">BIIIIII", body)
        self.offers.append({"time": time.monotonic(), "clipboard": number, "sequence": sequence,
                            "flags": flags, "formats": formats, "size": size,
                            "hash": high << 32 | low})

    def _on_DCLZ(self, body):
        _, _, mark, size = struct.unpack_from(">BIBI", body)
        data = body[10:10 + size]
        if mark == DATA_START:
            self._transfer = (data.decode("ascii").split(" "), [])
            return
        if self._transfer is None:
            raise ValueError("data without a start")
        if mark == DATA_CHUNK:
            self._transfer[1].append(data)
            return
        (version, encoding, _, size, wanted, *place), chunks = self._transfer
        self._transfer = None
        data = None
        if int(encoding) != ENCODING_UNAVAILABLE:
            if int(encoding) != ENCODING_NONE:
                raise ValueError("compressed contents are not supported here")
            data = b"".join(chunks)
            if len(data) != int(size):
                raise ValueError("%d bytes arrived instead of %s" % (len(data), size))
        wanted = int(wanted, 16)
        if int(version) == 1:
            self.received[wanted] = data
        else:
            self.parts[(wanted, int(place[0]), int(place[1]))] = data

    def request_contents(self, offer):
        """Asks for contents that the other screen has offered, as a paste does."""
        self.send(b"QCLD", "BII", offer["clipboard"], offer["hash"] >> 32,
                  offer["hash"] & 0xFFFFFFFF)

    def fetch_file(self, wanted, index, size, write, seconds, part_size=1024 * 1024, ahead=8):
        """Fetches a file of the other screen in parts, as a paste does, and hands each to
        write(). Returns how many bytes have arrived in time."""
        end = time.monotonic() + seconds
        requested = 0
        arrived = 0
        while arrived < size:
            while requested < size and requested < arrived + ahead * part_size:
                length = min(part_size, size - requested)
                self.send(b"QCLP", "BIIIIII", 0, wanted >> 32, wanted & 0xFFFFFFFF, index,
                          requested >> 32, requested & 0xFFFFFFFF, length)
                requested += length
            key = (wanted, index, arrived)
            if not self.wait(lambda: key in self.parts or not self.connected(),
                             end - time.monotonic()):
                break
            data = self.parts.pop(key, None)
            if data is None:
                break
            write(data)
            arrived += len(data)
        return arrived


class SimulatedLaptop(SimulatedScreen):
    """A laptop that connects to the InputLeap server of this computer."""

    def __init__(self, name="laptop", width=1600, height=900):
        super().__init__(name)
        self.width = width
        self.height = height
        # whether the mouse is here, where it is, and the keys and buttons that were used
        self.active = False
        self.position = (0, 0)
        self.input = []

    def connect(self, address, tls=None, seconds=30, buffer=None):
        """Connects, and keeps trying like a real one. Windows holds as many bytes for it as the
        buffer takes."""
        end = time.monotonic() + seconds
        while True:
            try:
                connection = socket.socket()
                if buffer:
                    connection.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, buffer)
                connection.settimeout(5)
                connection.connect(address)
                if tls:
                    connection = tls.wrap_socket(connection)
                self.start(connection)
                if self.wait(lambda: self.ready or not self.connected(), 10) and self.ready:
                    return
                raise ConnectionError("the server does not greet the laptop")
            except OSError as error:
                self.disconnect()
                if time.monotonic() > end:
                    raise ConnectionError("no connection to the server: %s" % error) from error
                time.sleep(0.5)

    def copy(self, contents):
        super().copy(contents)
        self.offer(contents)
        return contents

    def _on_disconnected(self):
        self.active = False

    # the server's greeting is the only message without a code of four letters
    def _on_Barr(self, _):
        name = self.name.encode("utf-8")
        self.send(b"Barrier", "hhI%ds" % len(name), 1, 6, len(name), name)

    def _on_QINF(self, _):
        x, y = self.position
        self.send(b"DINF", "hhhhhhh", 0, 0, self.width, self.height, 0, x, y)

    def _on_DSOP(self, body):
        values = struct.unpack(">%dI" % (len(body) // 4), body)[1:]
        options = dict(zip(values[::2], values[1::2]))
        offered = options.get(_option(b"CLCP"), 0) & CAPABILITIES
        if offered:
            self.send(b"CCAP", "I", offered)
        self.ready = True

    def _on_CINN(self, body):
        x, y, self.sequence, _ = struct.unpack(">hhIH", body)
        self.position = (x, y)
        self.active = True

    def _on_COUT(self, _):
        self.active = False

    def _on_DMMV(self, body):
        self.position = struct.unpack(">hh", body)

    def _on_DKDN(self, body):
        self.input.append(("key down",) + struct.unpack(">HHH", body))

    def _on_DKUP(self, body):
        self.input.append(("key up",) + struct.unpack(">HHH", body))


class SimulatedDesktop(SimulatedScreen):
    """A computer with an InputLeap server that the client of this computer connects to."""

    def __init__(self, name="desktop"):
        super().__init__(name)
        # whether the mouse is on the client, and the client's name and size
        self.client_active = False
        self.client_name = None
        self.client_size = None
        self.capabilities = 0
        self._offered = None
        self._listener = None
        self._tls = None

    def listen(self, address, tls=None):
        self._tls = tls
        self._listener = socket.socket()
        self._listener.bind(address)
        self._listener.listen(5)
        threading.Thread(target=self._accept, daemon=True).start()
        threading.Thread(target=self._keep_alive, daemon=True).start()

    def stop(self):
        self._listener.close()
        self.disconnect()

    def _accept(self):
        while True:
            try:
                connection, _ = self._listener.accept()
            except OSError:
                return
            try:
                connection.settimeout(10)
                if self._tls:
                    connection = self._tls.wrap_socket(connection, server_side=True)
                self.start(connection)
                self.send(b"Barrier", "hh", 1, 6)
            except OSError:
                # the client tries again
                connection.close()

    def _keep_alive(self):
        while self._listener.fileno() != -1:
            time.sleep(KEEP_ALIVE_SECONDS)
            try:
                if self.ready:
                    self.send(b"CALV")
            except OSError:
                pass

    def _on_CALV(self, _):
        pass

    def _on_disconnected(self):
        self.client_active = False
        self._offered = None

    def _on_Barr(self, body):
        # "Barrier", the version and the client's name
        size, = struct.unpack_from(">I", body, 7)
        self.client_name = body[11:11 + size].decode("utf-8")
        self.send(b"QINF")

    def _on_DINF(self, body):
        _, _, width, height, _, _, _ = struct.unpack(">hhhhhhh", body)
        first = self.client_size is None or not self.ready
        self.client_size = (width, height)
        self.send(b"CIAK")
        if first:
            self.send(b"CROP")
            options = (_option(b"CLCP"), CAPABILITIES)
            self.send(b"DSOP", "I%dI" % len(options), len(options), *options)

    def _on_CCAP(self, body):
        self.capabilities, = struct.unpack(">I", body)
        self.ready = True

    def copy(self, contents):
        super().copy(contents)
        if self.client_active:
            self._offer_latest()
        return contents

    def _on_CCLP(self, body):
        super()._on_CCLP(body)
        # the client's clipboard is the shared one now
        self.latest = None

    def _offer_latest(self):
        # a client gets the contents when the mouse arrives there
        if self.latest is not None and self.latest is not self._offered:
            self._offered = self.latest
            self.offer(self.latest)

    def enter(self, x=100, y=100):
        """The mouse moves to the client."""
        self.sequence += 1
        self.client_active = True
        self.send(b"CINN", "hhIH", x, y, self.sequence, 0)
        self._offer_latest()

    def leave(self):
        """The mouse comes back to this screen."""
        if self.client_active:
            self.client_active = False
            self.send(b"COUT")

    def move(self, x, y):
        self.send(b"DMMV", "hh", x, y)

    def click(self, x, y):
        self.move(x, y)
        time.sleep(0.05)
        self.send(b"DMDN", "b", 1)
        time.sleep(0.03)
        self.send(b"DMUP", "b", 1)

    def press_with_control(self, letter):
        """Presses Ctrl and a letter on the keyboard of this computer."""
        # the key, the keys that are held down, and the number of the key on the keyboard
        control = (0xEFE3, 0x0000, 0x001D)
        key = (ord(letter), 0x0002, {"c": 0x002E, "v": 0x002F}[letter])
        for code, values in ((b"DKDN", control), (b"DKDN", key), (b"DKUP", key),
                             (b"DKUP", control[:1] + (0x0002,) + control[2:])):
            self.send(code, "HHH", *values)
            time.sleep(0.02)
