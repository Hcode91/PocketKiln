# PC-98 font (pc98font.bin)

The PC-98's own font ROM is NEC's, so PocketKiln draws PC-98 text and answers the kanji character
generator with the **Shinonome 16-dot fonts** (東雲フォント) instead: public domain, by Yasuyuki Furukawa and the
/efont/ project (http://openlab.ring.gr.jp/efont/shinonome/).

The app ships the two BDF files as they are (app/src/main/assets/pc98) and reads them directly. For the desktop
runner a ready table can be made from `shnm8x16r.bdf` (JIS X 0201) and `shnmk16.bdf` (JIS X 0208):

    pcf2bdf shnm8x16r.pcf > shnm8x16r.bdf; pcf2bdf shnmk16.pcf > shnmk16.bdf
    python3 bdf2bin.py shnm8x16r.bdf shnmk16.bdf pc98font.bin

Layout: 256 half-width characters (8x16, a byte per row), then 94x94 JIS X 0208 characters
(16x16, two bytes per row, index (first byte - 21h) * 94 + (second byte - 21h)); 286,848 bytes.
