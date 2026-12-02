#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Tests of chanfs (chanfs/chanfs.c, include/chanfs_proto.h).

    test/test_chanfs.py [CHANFS]          (or under pytest)

chanfs is mounted on a scratch directory, and providers written here serve
it a scratch tree of their own over its socket, keeping each request they
get: what a program reading the mount sees is compared with the tree, and
what it cost with the requests.  CHANFS (or $CHANFS) is the chanfs to test,
else build/chanfs/chanfs beside this directory.
"""

import errno
import os
import random
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
CHANFS = os.environ.get("CHANFS") or os.path.join(HERE, "..", "build", "chanfs", "chanfs")

HDR = struct.Struct("<IIQQQQ")          # struct chanfs_msg
ATTR = struct.Struct("<IIQq")           # struct chanfs_attr
(HELLO, STAT, ATTR_T, READDIR, DIRENTS, READ, DATA, ERROR, OPEN, CLOSE, INVAL, NAME) = range(1, 13)
BLOCK = 64 << 10                        # (the tests mount with block=64)


def expect(cond, what):
    if not cond:
        raise AssertionError(what)


def wait_for(cond, seconds=5.0):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        v = cond()
        if v:
            return v
        time.sleep(0.02)
    return cond()


class Provider:
    """A provider serving the tree under root as name; requests are kept in
    self.log as (type, path, offset, length).  hold: paths whose READs get
    no answer (until close); fail: {path: errno} for READs."""

    def __init__(self, sock_path, name, root, delay=0.0):
        self.root, self.delay = root, delay
        self.log, self.hold, self.fail = [], set(), {}
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(sock_path)
        self.wlock = threading.Lock()
        self.send(HELLO, 0, 1, 0, name.encode())
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def send(self, t, req, a, b, payload=b""):
        with self.wlock:
            self.sock.sendall(HDR.pack(t, len(payload), 0, req, a, b) + payload)

    def _recv(self, n):
        buf = b""
        while len(buf) < n:
            got = self.sock.recv(n - len(buf))
            if not got:
                raise EOFError
            buf += got
        return buf

    def local(self, path):
        return os.path.join(self.root, path.lstrip("/"))

    @staticmethod
    def attr(st):
        return ATTR.pack(st.st_mode, st.st_nlink, st.st_size, int(st.st_mtime))

    def _run(self):
        try:
            while True:
                t, plen, _, req, a, b = HDR.unpack(self._recv(HDR.size))
                path = self._recv(plen).decode() if plen else ""
                self.log.append((t, path, a, b))
                if self.delay:
                    time.sleep(self.delay)
                if t == STAT:
                    try:
                        self.send(ATTR_T, req, 0, 0, self.attr(os.lstat(self.local(path))))
                    except OSError as e:
                        self.send(ERROR, req, e.errno, 0)
                elif t == READDIR:
                    try:
                        names = sorted(os.listdir(self.local(path)))
                    except OSError as e:
                        self.send(ERROR, req, e.errno, 0)
                        continue
                    # in two messages, the first saying more come
                    half = len(names) // 2
                    for part, more in ((names[:half], 1), (names[half:], 0)):
                        out = b""
                        for n in part:
                            st = os.lstat(os.path.join(self.local(path), n))
                            nb = n.encode()
                            out += self.attr(st) + struct.pack("<H", len(nb)) + nb
                        self.send(DIRENTS, req, 0, more, out)
                elif t == READ:
                    if path in self.hold:
                        continue
                    if path in self.fail:
                        self.send(ERROR, req, self.fail[path], 0)
                        continue
                    try:
                        with open(self.local(path), "rb") as f:
                            f.seek(a)
                            self.send(DATA, req, 0, 0, f.read(b))
                    except OSError as e:
                        self.send(ERROR, req, e.errno, 0)
        except (EOFError, OSError):
            pass

    def reads(self, path=None):
        return [(a, b) for t, p, a, b in self.log if t == READ and (path is None or p == path)]

    def close(self):
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()


class Mount:
    def __init__(self, workdir, *options):
        self.mnt = os.path.join(workdir, "mnt")
        os.mkdir(self.mnt)
        self.sock = self.mnt + ".sock"
        self.proc = subprocess.Popen([CHANFS, "-f", "-o", "block=64,timeout=1" + "".join("," + o for o in options),
                                      self.mnt], stdout=subprocess.DEVNULL,
                                     stderr=open(os.path.join(workdir, "chanfs.log"), "wb"))
        expect(wait_for(lambda: os.path.ismount(self.mnt) and os.path.exists(self.sock)),
               "chanfs did not mount (see %s/chanfs.log)" % workdir)

    def close(self):
        # (a read stuck in it keeps it busy: then chanfs goes first, which
        # fails the read, and the mount is let go lazily)
        if subprocess.run(["fusermount3", "-u", self.mnt], capture_output=True).returncode:
            self.proc.kill()
            subprocess.run(["fusermount3", "-uz", self.mnt], capture_output=True)
        try:
            self.proc.wait(5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(5)


def make_tree(root):
    os.makedirs(os.path.join(root, "films", "deep"))
    rnd = random.Random(1)
    big = bytes(rnd.getrandbits(8) for _ in range(3 * BLOCK + 1234))
    with open(os.path.join(root, "films", "movie.mkv"), "wb") as f:
        f.write(big)
    with open(os.path.join(root, "films", "movie.srt"), "w") as f:
        f.write("1\n00:00:01,000 --> 00:00:02,000\nhello\n")
    with open(os.path.join(root, "films", "deep", "huge.bin"), "wb") as f:
        f.write(bytes(rnd.getrandbits(8) for _ in range(40 * BLOCK)))
    with open(os.path.join(root, "empty"), "wb"):
        pass
    return big


def with_mount(test):
    def run():
        with tempfile.TemporaryDirectory(prefix="chanfs-test-") as w:
            remote = os.path.join(w, "remote")
            os.mkdir(remote)
            big = make_tree(remote)
            m = Mount(w)
            provs = []
            try:
                test(m, remote, big, lambda *a, **k: provs.append(Provider(m.sock, *a, **k)) or provs[-1])
            finally:
                for p in provs:
                    p.close()
                m.close()
    run.__name__ = test.__name__
    run.__doc__ = test.__doc__
    return run


@with_mount
def test_browse_and_read(m, remote, big, provider):
    """a provider's tree browsed (names, kinds, sizes) and read whole and at random places"""
    p = provider("far", remote)
    far = os.path.join(m.mnt, "far")
    expect(wait_for(lambda: os.path.isdir(far)), "no directory for the provider: %r" % os.listdir(m.mnt))
    expect(sorted(os.listdir(far)) == ["empty", "films"], os.listdir(far))
    films = os.path.join(far, "films")
    expect(sorted(os.listdir(films)) == ["deep", "movie.mkv", "movie.srt"], os.listdir(films))
    st = os.stat(os.path.join(films, "movie.mkv"))
    expect(stat.S_ISREG(st.st_mode) and st.st_size == len(big), "stat: %r" % (st,))
    expect(stat.S_ISDIR(os.stat(os.path.join(films, "deep")).st_mode), "deep is not a directory")
    expect(os.path.getsize(os.path.join(far, "empty")) == 0, "empty is not empty")
    with open(os.path.join(films, "movie.mkv"), "rb") as f:
        expect(f.read() == big, "the file read whole differs")
    rnd = random.Random(2)
    fd = os.open(os.path.join(films, "movie.mkv"), os.O_RDONLY)
    try:
        for _ in range(50):
            off = rnd.randrange(len(big))
            n = rnd.randrange(1, 100000)
            expect(os.pread(fd, n, off) == big[off:off + n], "pread %d at %d differs" % (n, off))
    finally:
        os.close(fd)
    with open(os.path.join(far, "empty"), "rb") as f:
        expect(f.read() == b"", "empty read something")
    expect(open(os.path.join(films, "movie.srt")).read().endswith("hello\n"), "the subtitles differ")


@with_mount
def test_readahead_cache_seek(m, remote, big, provider):
    """read in order: blocks ahead fetched; read again: nothing fetched; a seek far in: only blocks near it"""
    p = provider("far", remote, delay=0.01)
    huge = os.path.join(m.mnt, "far", "films", "deep", "huge.bin")
    expect(wait_for(lambda: os.path.exists(huge)), "no %s" % huge)
    fd = os.open(huge, os.O_RDONLY)
    try:
        os.pread(fd, 4096, 0)
        expect(wait_for(lambda: len(p.reads("/films/deep/huge.bin")) >= 5),
               "no read ahead: %r" % p.reads("/films/deep/huge.bin"))
        before = len(p.reads())
        os.pread(fd, 4096, 0)               # (the kernel may keep it too)
        os.pread(fd, 8192, 100)
        time.sleep(0.3)
        expect(len(p.reads()) == before, "read again, fetched again: %r" % p.reads()[before:])
        # far into it: the blocks there, not those before
        n0 = len(p.reads())
        off = 30 * BLOCK + 17
        data = os.pread(fd, 1000, off)
        with open(os.path.join(remote, "films", "deep", "huge.bin"), "rb") as f:
            f.seek(off)
            expect(data == f.read(1000), "the read far in differs")
        far_reads = p.reads()[n0:]
        expect(far_reads and min(a for a, _ in far_reads) >= 30 * BLOCK,
               "a seek to block 30 fetched %r" % far_reads)
    finally:
        os.close(fd)


@with_mount
def test_errors(m, remote, big, provider):
    """no such path: ENOENT; a provider's error for reads: that error; read-only; the socket its owner's alone"""
    p = provider("far", remote)
    far = os.path.join(m.mnt, "far")
    wait_for(lambda: os.path.isdir(far))
    try:
        os.stat(os.path.join(far, "nothere"))
        expect(False, "stat of a path not there succeeded")
    except FileNotFoundError:
        pass
    p.fail["/films/movie.srt"] = errno.EACCES
    try:
        open(os.path.join(far, "films", "movie.srt"), "rb").read()
        expect(False, "a read the provider refused succeeded")
    except PermissionError:
        pass
    for flags in (os.O_WRONLY, os.O_RDWR):
        try:
            os.close(os.open(os.path.join(far, "empty"), flags))
            expect(False, "opened for writing")
        except OSError as e:
            expect(e.errno in (errno.EROFS, errno.EACCES), "open for writing: %s" % e)
    expect(stat.S_IMODE(os.stat(m.sock).st_mode) & 0o077 == 0, "the socket is %o" % os.stat(m.sock).st_mode)


@with_mount
def test_inval_open_close(m, remote, big, provider):
    """OPEN and CLOSE told; a change the provider reports (INVAL) seen at once"""
    p = provider("far", remote)
    srt = os.path.join(m.mnt, "far", "films", "movie.srt")
    wait_for(lambda: os.path.exists(srt))
    f = open(srt, "rb")
    first = f.read()
    expect(wait_for(lambda: any(t == OPEN and path == "/films/movie.srt" for t, path, _, _ in p.log)), "no OPEN")
    f.close()
    expect(wait_for(lambda: any(t == CLOSE and path == "/films/movie.srt" for t, path, _, _ in p.log)), "no CLOSE")
    with open(os.path.join(remote, "films", "movie.srt"), "w") as g:
        g.write("changed, and longer than it was before\n")
    p.send(INVAL, 0, 0, 0, b"/films/movie.srt")
    time.sleep(0.1)
    expect(open(srt, "rb").read() == b"changed, and longer than it was before\n",
           "after INVAL: %r (was %r)" % (open(srt, "rb").read(), first))


@with_mount
def test_providers_come_and_go(m, remote, big, provider):
    """two providers of one name: NAME and NAME-2, each told which; one gone: its directory goes, a read waiting for it fails (EIO)"""
    a = provider("far", remote)
    expect(wait_for(lambda: os.listdir(m.mnt) == ["far"]), os.listdir(m.mnt))   # (a is "far")
    b = provider("far", remote)
    expect(wait_for(lambda: sorted(os.listdir(m.mnt)) == ["far", "far-2"]), os.listdir(m.mnt))
    # each was told the directory it got (NAME)
    names = lambda p: [path for t, path, _, _ in p.log if t == NAME]
    expect(wait_for(lambda: names(a) == ["far"] and names(b) == ["far-2"]),
           "NAME: %r %r" % (names(a), names(b)))
    b.hold.add("/films/movie.mkv")
    path = os.path.join(m.mnt, "far-2", "films", "movie.mkv")
    result = {}

    def reader():
        try:
            with open(path, "rb") as f:
                result["data"] = f.read(100)
        except OSError as e:
            result["err"] = e.errno

    t = threading.Thread(target=reader)
    t.start()
    expect(wait_for(lambda: b.reads("/films/movie.mkv")), "the read did not reach the provider")
    time.sleep(0.2)
    expect(t.is_alive(), "the read did not wait for the provider: %r" % result)
    b.close()
    t.join(5)
    expect(result.get("err") == errno.EIO, "a read waiting for a provider gone: %r" % result)
    expect(wait_for(lambda: os.listdir(m.mnt) == ["far"]), "after one went: %r" % os.listdir(m.mnt))
    with open(os.path.join(m.mnt, "far", "films", "movie.mkv"), "rb") as f:
        expect(f.read(1000) == big[:1000], "the other provider's file")


TESTS = [test_browse_and_read, test_readahead_cache_seek, test_errors, test_inval_open_close,
         test_providers_come_and_go]


def main(argv):
    global CHANFS
    if argv:
        CHANFS = os.path.abspath(argv[0])
    if not os.access(CHANFS, os.X_OK):
        print("no chanfs at %s" % CHANFS)
        return 2
    failed = 0
    for t in TESTS:
        t0 = time.monotonic()
        try:
            t()
            print("%-28s ok     %5.1fs" % (t.__name__[5:], time.monotonic() - t0))
        except Exception as e:
            failed += 1
            print("%-28s FAIL   %5.1fs  %s: %s" % (t.__name__[5:], time.monotonic() - t0, type(e).__name__, e))
    print("%d passed, %d failed" % (len(TESTS) - failed, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
