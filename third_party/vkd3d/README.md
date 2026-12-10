# vkd3d-shader headers

`include/vkd3d_shader.h` and `include/vkd3d_types.h` are vkd3d's public API headers, unmodified,
from the `vkd3d-2.2` tag of https://gitlab.winehq.org/wine/vkd3d (LGPL-2.1-or-later, see
`licenses/vkd3d-LGPL.txt`). They declare the types the runtime uses to call the library.

The library itself (`libvkd3d-shader.so`) is unmodified and separate: it is built by
`tools/android/build_vkd3d.sh` and loaded at run time, so it can be replaced.
