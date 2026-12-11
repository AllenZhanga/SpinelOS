"""Private checkpoints and bounded audit logs, independent of a desktop process."""
from contextlib import contextmanager
import fcntl
import json
import os
from pathlib import Path
import stat
import time
import uuid


class StateError(RuntimeError):
    pass


class Busy(StateError):
    pass


class Store:
    def __init__(self, directory, create=False):
        self.path = Path(directory).absolute()
        if create:
            self.path.mkdir(mode=0o700, parents=True, exist_ok=True)
        info = self.path.lstat()
        if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o077:
            raise StateError('state directory must be private, owned by this user, and not a symlink')
        self.fd = os.open(self.path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)

    def close(self):
        os.close(self.fd)

    def _open(self, name, flags):
        fd = os.open(name, flags | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600, dir_fd=self.fd)
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o077 or info.st_nlink != 1:
            os.close(fd)
            raise StateError('unsafe state file')
        return fd

    def read(self, name):
        try:
            fd = self._open(name, os.O_RDONLY)
        except FileNotFoundError:
            return None
        with os.fdopen(fd, 'rb') as stream:
            data = stream.read(65537)
        if len(data) > 65536:
            raise StateError('state file exceeds limit')
        try:
            value = json.loads(data)
        except (ValueError, UnicodeError) as error:
            raise StateError('invalid state JSON') from error
        if not isinstance(value, dict):
            raise StateError('state must be an object')
        return value

    def write(self, name, value):
        data = (json.dumps(value, sort_keys=True) + '\n').encode()
        if len(data) > 65536:
            raise StateError('state exceeds limit')
        temporary = '.tmp-' + uuid.uuid4().hex
        try:
            fd = self._open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL)
            with os.fdopen(fd, 'wb') as stream:
                stream.write(data)
                stream.flush()
                os.fsync(stream.fileno())
            os.replace(temporary, name, src_dir_fd=self.fd, dst_dir_fd=self.fd)
            os.fsync(self.fd)
        finally:
            try:
                os.unlink(temporary, dir_fd=self.fd)
            except FileNotFoundError:
                pass

    @contextmanager
    def lock(self):
        fd = self._open('controller.lock', os.O_RDWR | os.O_CREAT)
        try:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError as error:
                raise Busy('another controller owns this session') from error
            yield
        finally:
            os.close(fd)

    def event(self, **fields):
        line = (json.dumps({'time': time.time(), **fields}, sort_keys=True) + '\n').encode()
        fd = self._open('events.jsonl', os.O_WRONLY | os.O_APPEND | os.O_CREAT)
        try:
            if os.fstat(fd).st_size + len(line) > 65536:
                # Only the exclusively locked controller writes audit events.
                try:
                    os.replace('events.jsonl.1', 'events.jsonl.2', src_dir_fd=self.fd, dst_dir_fd=self.fd)
                except FileNotFoundError:
                    pass
                os.replace('events.jsonl', 'events.jsonl.1', src_dir_fd=self.fd, dst_dir_fd=self.fd)
                old_fd, fd = fd, -1
                os.close(old_fd)
                fd = self._open('events.jsonl', os.O_WRONLY | os.O_APPEND | os.O_CREAT)
            with os.fdopen(fd, 'ab', closefd=False) as stream:
                stream.write(line)
                stream.flush()
                os.fsync(stream.fileno())
        finally:
            if fd >= 0:
                os.close(fd)
