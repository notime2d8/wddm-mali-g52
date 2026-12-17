# Mesa for the RG Vita Pro, as patches

The user-mode drivers of the RG Vita Pro build (Mali 7.11.47.2874):
Vulkan (PanVK, `malivk_*.dll`), OpenGL (Panfrost under WGL, with Zink as
an opt-in) and Direct3D 10/11 (Mesa's D3D10 frontend with hardware video
decode), all from one Mesa tree. This series takes
the place of the separate Vulkan, OpenGL and Direct3D series the branch
had before; upstream's [mesa-patches](../mesa-patches/) stay as they
are, for the other boards.

- Base: Mesa `main` at `76c1e749f95b4ecae1174115f84da3a31fb866f4`
  (2026-11-26, `VERSION` 27.0.0-devel).
- `0000`: the Android Vita port of PanVK (Bifrost v7 geometry shaders,
  transform feedback, robustness2, kbase interface) on that commit. It is
  a plain diff, so apply it with `git apply`.
- `0001`-`0007`: the Windows work, one patch per part: the Win32 build
  and the malikm shim (with WDDM 2.0 GPU virtual addressing), the
  Panfrost compiler and libraries, PanVK, the Win32 WSI, Panfrost OpenGL
  (and the Gallium side of Direct3D 11 tessellation), Zink, and the
  Direct3D UMD.

The private history had a few hundred commits on several branches; they
are folded into one patch per part.

```sh
git clone https://gitlab.freedesktop.org/mesa/mesa.git && cd mesa
git checkout -b vita 76c1e749f95b4ecae1174115f84da3a31fb866f4
git apply --index ../mesa-vita/0000-*.patch && git commit -m "Android Vita port"
git am ../mesa-vita/000[1-7]-*.patch
```

The patches add to Mesa and keep Mesa's licence (MIT).
