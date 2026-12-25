"""The plugin in a program that has loaded another FFmpeg with the same DLL names.

  python tests/dll_clash.py <folder with another avfilter-12.dll> [folder of avslavfi.dll]
"""
import ctypes as C, os, pathlib, sys

other = pathlib.Path(sys.argv[1]).resolve()
plugin = pathlib.Path(sys.argv[2] if len(sys.argv) > 2 else pathlib.Path(__file__).parent.parent / "build/bin").resolve() / "avslavfi.dll"

os.add_dll_directory(str(other))
host = C.WinDLL(str(next(other.glob("avfilter-*.dll"))))
host.av_version = C.WinDLL(str(next(other.glob("avutil-*.dll")))).av_version_info
host.av_version.restype = C.c_char_p
print("host:  ", host.av_version().decode())


class Value(C.Structure):  # AVS_Value
    class U(C.Union):
        _fields_ = [("p", C.c_void_p), ("s", C.c_char_p), ("i", C.c_int)]
    _anonymous_ = ["u"]
    _fields_ = [("type", C.c_short), ("n", C.c_short), ("u", U)]


avs = C.WinDLL("avisynth.dll")
avs.avs_create_script_environment.restype = C.c_void_p
avs.avs_invoke.restype = Value
avs.avs_invoke.argtypes = [C.c_void_p, C.c_char_p, Value, C.c_void_p]
env = avs.avs_create_script_environment(8)


def ev(script):
    arg = Value(ord("s"), 0)
    arg.s = script.encode()
    r = avs.avs_invoke(env, b"Eval", arg, None)
    if r.type == ord("e"):
        sys.exit("FAILED: " + r.s.decode(errors="replace"))
    return r


ev(f'LoadPlugin("{plugin}")')
print("plugin:", ev("LavfiVersion()").s.decode())
print("a graph gives", ev('LavfiSource("testsrc2=s=320x240:r=25,format=yuv420p", frames=9).Lavfi("gblur").Subtitle("x")\nString(last.FrameCount)').s.decode(), "frames")
