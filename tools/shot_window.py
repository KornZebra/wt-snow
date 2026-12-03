"""Capture a window's own surface into a PNG (ctypes GDI + mkico's PNG encoder).

PrintWindow(PW_RENDERFULLCONTENT) grabs the DWM-composited surface, so a D3D
backed window (our ImGui panel) is captured correctly even when it is occluded
or has other windows on top of it.

usage: python tools/shot_window.py <window-class> <out.png> [max-width]
"""
import ctypes
import ctypes.wintypes as wt
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mkico

user32 = ctypes.WinDLL('user32', use_last_error=True)
gdi32 = ctypes.WinDLL('gdi32', use_last_error=True)

cls_name = sys.argv[1]
out_path = sys.argv[2]
max_w = int(sys.argv[3]) if len(sys.argv) > 3 else 0

ENUMPROC = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
found = []


def cb(h, lp):
    buf = ctypes.create_unicode_buffer(256)
    user32.GetClassNameW(h, buf, 256)
    if buf.value == cls_name:
        found.append(h)
    return True


user32.EnumWindows(ENUMPROC(cb), 0)
if not found:
    raise SystemExit('window class %s not found' % cls_name)
hwnd = found[0]
print('hwnd = %d' % hwnd)

rect = wt.RECT()
user32.GetWindowRect(hwnd, ctypes.byref(rect))
w, h = rect.right - rect.left, rect.bottom - rect.top
print('size = %dx%d' % (w, h))


class BIH(ctypes.Structure):
    _fields_ = [('biSize', wt.DWORD), ('biWidth', wt.LONG), ('biHeight', wt.LONG),
                ('biPlanes', wt.WORD), ('biBitCount', wt.WORD),
                ('biCompression', wt.DWORD), ('biSizeImage', wt.DWORD),
                ('biXPelsPerMeter', wt.LONG), ('biYPelsPerMeter', wt.LONG),
                ('biClrUsed', wt.DWORD), ('biClrImportant', wt.DWORD)]


screen = user32.GetDC(None)
mem = gdi32.CreateCompatibleDC(screen)

bi = BIH()
bi.biSize = ctypes.sizeof(BIH)
bi.biWidth = w
bi.biHeight = -h           # top-down
bi.biPlanes = 1
bi.biBitCount = 32
bi.biCompression = 0

bits = ctypes.c_void_p()
hbm = gdi32.CreateDIBSection(mem, ctypes.byref(bi), 0, ctypes.byref(bits), None, 0)
old = gdi32.SelectObject(mem, hbm)

# fill with a neutral background first, then let PrintWindow paint over it
brush = gdi32.CreateSolidBrush(0x00202020)
user32.FillRect(mem, ctypes.byref(rect), brush)

PW_RENDERFULLCONTENT = 0x00000002
ok = user32.PrintWindow(hwnd, mem, PW_RENDERFULLCONTENT)
print('PrintWindow = %s' % bool(ok))

raw = ctypes.string_at(bits, w * h * 4)
rgba = bytearray(w * h * 4)
for i in range(w * h):
    b, g, r = raw[i * 4], raw[i * 4 + 1], raw[i * 4 + 2]
    rgba[i * 4] = r
    rgba[i * 4 + 1] = g
    rgba[i * 4 + 2] = b
    rgba[i * 4 + 3] = 255

# optional downscale (box filter) so the file stays reasonable
if max_w and w > max_w:
    scale = max_w / w
    nw, nh = max_w, int(h * scale)
    out = bytearray(nw * nh * 4)
    for y in range(nh):
        sy = int(y / scale)
        for x in range(nw):
            sx = int(x / scale)
            si = (sy * w + sx) * 4
            di = (y * nw + x) * 4
            out[di:di + 4] = rgba[si:si + 4]
    rgba, w, h = out, nw, nh
    print('scaled to %dx%d' % (w, h))

open(out_path, 'wb').write(mkico.png_encode(w, h, rgba))
print('saved %s (%dx%d)' % (out_path, w, h))

gdi32.SelectObject(mem, old)
gdi32.DeleteObject(hbm)
gdi32.DeleteObject(brush)
gdi32.DeleteDC(mem)
user32.ReleaseDC(None, screen)
