package com.nokia.mid.sound;

import java.io.ByteArrayOutputStream;

/** Sound data to PCM: square-wave tones, Nokia Smart Messaging ringtones ("OTT"), and WAV files. */
final class Tones {
    private Tones() {}

    static short[] square(int freq, int ms, int rate) {
        int n = Math.max(1, (int) ((long) ms * rate / 1000));
        short[] out = new short[n];
        if (freq <= 0) return out;
        double period = (double) rate / freq;
        for (int i = 0; i < n; i++) out[i] = (short) (((i % period) < period / 2) ? 6000 : -6000);
        return out;
    }

    /** Reads bits most significant first. */
    private static final class Bits {
        final byte[] d; int pos;
        Bits(byte[] d) { this.d = d; }
        int get(int n) {
            int v = 0;
            for (int i = 0; i < n; i++) {
                int byteI = pos >> 3;
                int bit = byteI < d.length ? (d[byteI] >> (7 - (pos & 7))) & 1 : 0;
                v = (v << 1) | bit; pos++;
            }
            return v;
        }
        boolean more(int n) { return pos + n <= d.length * 8; }
        void align() { pos = (pos + 7) & ~7; }
    }

    private static final int[] BPM = {25, 28, 31, 35, 40, 45, 50, 56, 63, 70, 80, 90, 100, 112, 125, 140, 160, 180, 200,
        225, 250, 285, 320, 355, 400, 450, 500, 565, 635, 715, 800, 900};

    /** A Smart Messaging ringtone: notes, scales (octaves), styles, tempo; patterns played with their repeats. */
    static short[] ott(byte[] data, int rate) {
        try {
            Bits b = new Bits(data);
            int commands = b.get(8);
            int songType = -1;
            for (int c = 0; c < commands && b.more(7); c++) {
                int cmd = b.get(7);
                if (cmd == 0x25) { b.get(1); continue; }   /* ringing-tone-programming (then a filler bit) */
                if (cmd == 0x1d) { songType = b.get(3); break; }   /* sound: the song follows */
                if (cmd == 0x0a) { b.get(1); continue; }   /* unicode */
                b.get(1);
            }
            if (songType != 1 && songType != 2) return null;   /* basic or temporary song */
            if (songType == 1) { int len = b.get(4); for (int i = 0; i < len; i++) b.get(8); }   /* the title */
            int patterns = b.get(8);
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            int scale = 1, style = 0, bpm = 63, volume = 7;   /* (scale-2, A = 880 Hz, unless the tone says) */
            for (int p = 0; p < patterns && b.more(3); p++) {
                if (b.get(3) != 0) return null;   /* pattern header */
                b.get(2);                          /* pattern id */
                int loops = b.get(4);
                int count = b.get(8);
                ByteArrayOutputStream pat = new ByteArrayOutputStream();
                for (int i = 0; i < count && b.more(3); i++) {
                    int ins = b.get(3);
                    switch (ins) {
                        case 1: {   /* note: pitch, duration, its specifier */
                            int note = b.get(4), dur = b.get(3), spec = b.get(2);
                            double beats = 4.0 / (1 << dur);
                            if (spec == 1) beats *= 1.5; else if (spec == 2) beats *= 1.75; else if (spec == 3) beats *= 2.0 / 3;
                            int ms = (int) (beats * 60000 / bpm);
                            double f = 0;
                            if (note >= 1 && note <= 12) f = 440.0 * (1 << scale) * Math.pow(2, (note - 10) / 12.0);   /* scale 0: A = 440 Hz */
                            writeNote(pat, f, ms, style, volume, rate);
                            break;
                        }
                        case 2: scale = b.get(2); break;
                        case 3: style = b.get(2); break;
                        case 4: bpm = BPM[b.get(5)]; break;
                        case 5: volume = b.get(4); break;
                        default: i = count; break;
                    }
                }
                byte[] pb = pat.toByteArray();
                int times = loops == 15 ? 1 : 1 + loops;   /* (15: forever; once here) */
                for (int t = 0; t < times; t++) out.write(pb, 0, pb.length);
            }
            byte[] o = out.toByteArray();
            if (o.length == 0) return null;
            short[] s = new short[o.length / 2];
            for (int i = 0; i < s.length; i++) s[i] = (short) ((o[2 * i] & 0xff) | (o[2 * i + 1] << 8));
            return s;
        } catch (RuntimeException e) {
            return null;
        }
    }

    private static void writeNote(ByteArrayOutputStream out, double f, int ms, int style, int volume, int rate) {
        int n = (int) ((long) ms * rate / 1000);
        int sound = style == 1 ? n : style == 2 ? n / 2 : n * 7 / 8;   /* continuous, staccato, natural */
        int amp = 600 * Math.max(1, volume) + 1000;
        double period = f > 0 ? rate / f : 0;
        for (int i = 0; i < n; i++) {
            int v = 0;
            if (f > 0 && i < sound) v = (i % period) < period / 2 ? amp : -amp;
            out.write(v & 0xff); out.write((v >> 8) & 0xff);
        }
    }

    /** A PCM WAV (8 or 16 bits, mono or stereo) as 16-bit mono; rate[0] its rate. */
    static short[] wav(byte[] d, int[] rate) {
        if (d.length < 44 || d[0] != 'R' || d[8] != 'W') return null;
        int p = 12, ch = 1, bits = 16, fmt = 1;
        rate[0] = 8000;
        while (p + 8 <= d.length) {
            int len = le32(d, p + 4);
            if (d[p] == 'f' && d[p + 1] == 'm') { fmt = le16(d, p + 8); ch = le16(d, p + 10); rate[0] = le32(d, p + 12); bits = le16(d, p + 22); }
            else if (d[p] == 'd' && d[p + 1] == 'a') {
                if (fmt != 1) return null;
                int n = Math.min(len, d.length - p - 8), frame = ch * bits / 8, frames = n / frame;
                short[] s = new short[frames];
                for (int i = 0; i < frames; i++) {
                    int q = p + 8 + i * frame;
                    s[i] = bits == 8 ? (short) (((d[q] & 0xff) - 128) << 8) : (short) le16(d, q);
                }
                return s;
            }
            p += 8 + len + (len & 1);
        }
        return null;
    }
    private static int le16(byte[] d, int p) { return (short) ((d[p] & 0xff) | (d[p + 1] << 8)); }
    private static int le32(byte[] d, int p) { return (d[p] & 0xff) | (d[p + 1] & 0xff) << 8 | (d[p + 2] & 0xff) << 16 | d[p + 3] << 24; }
}
