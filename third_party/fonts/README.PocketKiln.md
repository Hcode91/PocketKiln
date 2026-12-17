# Fonts

`Arimo-Regular.ttf` and `Arimo-Bold.ttf`: Arimo (metrically compatible with Arial), from
https://github.com/google/fonts (`ofl/arimo/Arimo[wght].ttf`), licensed under the SIL Open Font License 1.1 (`OFL.txt`).

Made from the variable font with fontTools: static instances at weight 400 and 700
(`fontTools.varLib.instancer`), then subset to Latin-1 and the Windows-1252 punctuation (`pyftsubset`).

Used by the runtime's GDI text (`kiln/runtime/rt_gui.cpp`), built into the library with `.incbin`.
