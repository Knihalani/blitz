"""Zero-dep Python FFI wrapper for libblitz.so (~12-18 us/call, zero fork/exec!)."""
import ctypes, os

_LIB_PATHS = [
    os.path.expanduser("~/.local/lib/blitz/libblitz.so"),
    os.path.join(os.path.dirname(__file__), "..", "bin", "libblitz.so"),
    "/usr/local/lib/libblitz.so",
]

class Blitz:
    def __init__(self, lib_path=None, buf_bytes=256 * 1024):
        path = lib_path or next((p for p in _LIB_PATHS if os.path.exists(p)), None)
        if not path:
            raise FileNotFoundError("libblitz.so not found; run `make install` in blitz")
        self._lib = ctypes.CDLL(path)
        self._lib.blitz_ffi_exec.argtypes = [
            ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_int)
        ]
        self._lib.blitz_ffi_exec.restype = ctypes.c_int
        self._lib.blitz_ffi_sh.argtypes = [
            ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_int)
        ]
        self._lib.blitz_ffi_sh.restype = ctypes.c_int
        self._buf = ctypes.create_string_buffer(buf_bytes)
        self._cap = buf_bytes

    def run(self, cmd: str) -> tuple[int, str]:
        rc = ctypes.c_int(0)
        n = self._lib.blitz_ffi_exec(cmd.encode("utf-8"), self._buf, self._cap, ctypes.byref(rc))
        return rc.value, self._buf.raw[:max(0, n)].decode("utf-8", errors="replace")

    def sh(self, script: str) -> tuple[int, str]:
        rc = ctypes.c_int(0)
        n = self._lib.blitz_ffi_sh(script.encode("utf-8"), self._buf, self._cap, ctypes.byref(rc))
        return rc.value, self._buf.raw[:max(0, n)].decode("utf-8", errors="replace")

if __name__ == "__main__":
    import sys
    b = Blitz()
    rc, out = b.run(" ".join(sys.argv[1:]) or "z --doctor")
    sys.stdout.write(out)
    sys.exit(rc)
