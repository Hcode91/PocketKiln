# libtess2

SGI's polygon tessellator (the one inside GLU), as libtess2 by Mikko Mononen: `Source/` and `Include/` of
https://github.com/memononen/libtess2 at commit 8dbd6483e920311a58c9af10a10beb278efebc36, unchanged.
SGI Free Software License B 2.0 (`LICENSE.txt`). Used by the PC runtime's glu32.dll replacement
(`kiln/runtime/rt_glu.cpp`): Cube World triangulates its outlines with gluTess.
