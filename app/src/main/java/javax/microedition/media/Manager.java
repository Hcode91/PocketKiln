package javax.microedition.media;

import com.hcode91.pocketkiln.j2me.J2me;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Makes players. WAV sounds (8- or 16-bit PCM) are played through the phone's sound; anything else (MIDI, tones,
 * AMR) is played silently, but each player still goes through its states and tells its listeners it started and
 * reached its end (after its length, when it can be worked out from a MIDI file, else a second), as games wait for.
 */
public final class Manager {
    public static final String TONE_DEVICE_LOCATOR = "device://tone", MIDI_DEVICE_LOCATOR = "device://midi";
    private static final AtomicInteger ids = new AtomicInteger(1000);
    private Manager() {}

    public static String[] getSupportedContentTypes(String protocol) {
        return new String[]{"audio/x-wav", "audio/wav", "audio/midi", "audio/x-midi", "audio/sp-midi", "audio/x-tone-seq", "audio/amr", "audio/mpeg"};
    }
    public static String[] getSupportedProtocols(String contentType) { return new String[]{"device", "resource"}; }

    public static Player createPlayer(String locator) throws IOException, MediaException {
        if (locator == null) throw new IllegalArgumentException();
        if (locator.startsWith("resource:")) {
            InputStream in = J2me.resource(locator.substring(9));
            if (in == null) throw new MediaException("no " + locator);
            return createPlayer(in, locator.endsWith(".wav") ? "audio/x-wav" : "audio/midi");
        }
        return new SoundPlayer(new byte[0], locator.equals(TONE_DEVICE_LOCATOR) ? "audio/x-tone-seq" : "audio/midi");
    }

    public static Player createPlayer(InputStream stream, String type) throws IOException, MediaException {
        if (stream == null) throw new IllegalArgumentException();
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        byte[] buf = new byte[8192];
        for (int n; (n = stream.read(buf)) > 0; ) b.write(buf, 0, n);
        byte[] data = b.toByteArray();
        if (type == null) type = data.length > 4 && data[0] == 'R' && data[1] == 'I' ? "audio/x-wav" : "audio/midi";
        return new SoundPlayer(data, type);
    }

    public static void playTone(int note, int duration, int volume) throws MediaException {
        if (note < 0 || note > 127 || duration <= 0) throw new IllegalArgumentException();
        // a square wave at the note's pitch
        int rate = 22050, n = Math.min(rate * 5, rate * duration / 1000);
        double f = 440 * Math.pow(2, (note - 69) / 12.0);
        short[] pcm = new short[n];
        short amp = (short) (Math.max(0, Math.min(100, volume)) * 80);
        for (int i = 0; i < n; i++) pcm[i] = ((int) (i * f * 2 / rate) & 1) == 0 ? amp : (short) -amp;
        J2me.platform.playSound(ids.incrementAndGet(), pcm, rate, 1);
    }

    static final int TONE_RATE = 22050;

    /**
     * A tone sequence (ToneControl) as PCM: VERSION, then optional TEMPO (beats per minute / 4) and RESOLUTION (notes
     * per whole note), block definitions, then the events: a note (or SILENCE) and its duration, PLAY_BLOCK, SET_VOLUME,
     * REPEAT. Notes are square waves.
     */
    static short[] toneSequence(byte[] seq) {
        java.util.ArrayList<Short> out = new java.util.ArrayList<>();
        if (seq == null || seq.length < 2) return new short[0];
        int tempo = 30 * 4, resolution = 64, volume = 100;
        int[] blockStart = new int[128];
        java.util.Arrays.fill(blockStart, -1);
        int p = 2;   // past VERSION, 1
        java.util.ArrayDeque<int[]> calls = new java.util.ArrayDeque<>();   // (return position, block) of PLAY_BLOCKs
        int guard = 0;
        try {
            while (p + 1 < seq.length && guard++ < 100000) {
                int ev = seq[p], arg = seq[p + 1];
                if (ev == javax.microedition.media.control.ToneControl.TEMPO) { tempo = (arg & 0xff) * 4; p += 2; continue; }
                if (ev == javax.microedition.media.control.ToneControl.RESOLUTION) { resolution = Math.max(1, arg & 0xff); p += 2; continue; }
                if (ev == javax.microedition.media.control.ToneControl.BLOCK_START) {
                    blockStart[arg & 127] = p + 2;
                    int q = p + 2;   // skip to its end: it plays when PLAY_BLOCK asks
                    while (q + 1 < seq.length && !(seq[q] == javax.microedition.media.control.ToneControl.BLOCK_END && seq[q + 1] == arg)) q += 2;
                    p = q + 2;
                    continue;
                }
                if (ev == javax.microedition.media.control.ToneControl.BLOCK_END) {
                    if (calls.isEmpty()) { p += 2; continue; }
                    p = calls.pop()[0];
                    continue;
                }
                if (ev == javax.microedition.media.control.ToneControl.PLAY_BLOCK) {
                    int at = blockStart[arg & 127];
                    if (at >= 0 && calls.size() < 32) { calls.push(new int[]{p + 2, arg}); p = at; } else p += 2;
                    continue;
                }
                if (ev == javax.microedition.media.control.ToneControl.SET_VOLUME) { volume = Math.max(0, Math.min(100, arg)); p += 2; continue; }
                int repeat = 1;
                if (ev == javax.microedition.media.control.ToneControl.REPEAT) { repeat = Math.max(1, arg & 0xff); p += 2; if (p + 1 >= seq.length) break; ev = seq[p]; arg = seq[p + 1]; }
                if (ev < -1) { p += 2; continue; }   // anything else unknown
                int dur = arg & 0xff;
                long ms = (long) dur * 60000L * 4 / Math.max(1, (long) tempo * resolution);
                int n = (int) Math.min(TONE_RATE * 10L, TONE_RATE * ms / 1000);
                double f = ev == javax.microedition.media.control.ToneControl.SILENCE ? 0 : 440 * Math.pow(2, (ev - 69) / 12.0);
                short amp = (short) (volume * 80);
                for (int r = 0; r < repeat; r++)
                    for (int i = 0; i < n; i++) out.add(f == 0 ? 0 : ((int) (i * f * 2 / TONE_RATE) & 1) == 0 ? amp : (short) -amp);
                p += 2;
                if (out.size() > TONE_RATE * 120) break;   // two minutes at most
            }
        } catch (RuntimeException e) { /* what was read so far */ }
        short[] r = new short[out.size()];
        for (int i = 0; i < r.length; i++) r[i] = out.get(i);
        return r;
    }

    /** The one kind of player: a sound held in memory. */
    static final class SoundPlayer implements Player, javax.microedition.media.control.VolumeControl, javax.microedition.media.control.ToneControl {
        private final byte[] data;
        private final String type;
        private final int id = ids.incrementAndGet();
        private final List<PlayerListener> listeners = new ArrayList<>();
        private volatile int state = UNREALIZED;
        private int loops = 1, level = 100;
        private boolean muted;
        private long startedAt, length;
        private short[] pcm;
        private int rate;
        private Thread timer;

        SoundPlayer(byte[] data, String type) {
            this.data = data;
            this.type = type;
            decode();
        }

        private void decode() {
            if (data.length > 44 && data[0] == 'R' && data[1] == 'I' && data[2] == 'F' && data[3] == 'F') {
                // RIFF/WAVE: the fmt chunk, then the data chunk
                int p = 12, ch = 1, bits = 16;
                while (p + 8 <= data.length) {
                    int len = le32(p + 4);
                    if (data[p] == 'f' && data[p + 1] == 'm' && data[p + 2] == 't') {
                        if ((data[p + 8] & 0xff | (data[p + 9] & 0xff) << 8) != 1) return;   // only plain PCM
                        ch = data[p + 10] & 0xff | (data[p + 11] & 0xff) << 8;
                        rate = le32(p + 12);
                        bits = data[p + 22] & 0xff;
                    } else if (data[p] == 'd' && data[p + 1] == 'a' && data[p + 2] == 't' && data[p + 3] == 'a') {
                        int n = Math.min(len, data.length - p - 8), step = (bits / 8) * Math.max(1, ch);
                        if (step <= 0) return;
                        pcm = new short[n / step];
                        for (int i = 0; i < pcm.length; i++) {
                            int at = p + 8 + i * step;   // the first channel
                            pcm[i] = bits == 8 ? (short) (((data[at] & 0xff) - 128) << 8) : (short) (data[at] & 0xff | data[at + 1] << 8);
                        }
                        length = rate > 0 ? pcm.length * 1000000L / rate : 0;
                        return;
                    }
                    p += 8 + len + (len & 1);
                }
            } else if (data.length > 14 && data[0] == 'M' && data[1] == 'T' && data[2] == 'h' && data[3] == 'd') {
                length = midiLength();
            }
        }

        private int le32(int p) { return data[p] & 0xff | (data[p + 1] & 0xff) << 8 | (data[p + 2] & 0xff) << 16 | (data[p + 3] & 0xff) << 24; }
        private int be32(int p) { return (data[p] & 0xff) << 24 | (data[p + 1] & 0xff) << 16 | (data[p + 2] & 0xff) << 8 | (data[p + 3] & 0xff); }

        /** A MIDI file's length in microseconds: its longest track, at its tempo changes (in the first track's order). */
        private long midiLength() {
            try {
                int division = (data[12] & 0xff) << 8 | (data[13] & 0xff);
                if (division <= 0 || (division & 0x8000) != 0) return 1000000;
                long best = 0;
                int p = 8 + be32(4);
                while (p + 8 <= data.length) {
                    int len = be32(p + 4), q = p + 8, end = Math.min(data.length, q + len);
                    long us = 0, tempo = 500000;
                    int running = 0;
                    while (q < end) {
                        long delta = 0;
                        int b;
                        do { b = data[q++] & 0xff; delta = delta << 7 | (b & 0x7f); } while ((b & 0x80) != 0 && q < end);
                        us += delta * tempo / division;
                        if (q >= end) break;
                        int st = data[q] & 0xff;
                        if (st >= 0x80) { q++; if (st < 0xF0) running = st; } else st = running;
                        if (st == 0xFF) {
                            int type = data[q++] & 0xff;
                            long l = 0;
                            do { b = data[q++] & 0xff; l = l << 7 | (b & 0x7f); } while ((b & 0x80) != 0);
                            if (type == 0x51 && l == 3) tempo = (data[q] & 0xff) << 16 | (data[q + 1] & 0xff) << 8 | (data[q + 2] & 0xff);
                            q += (int) l;
                        } else if (st == 0xF0 || st == 0xF7) {
                            long l = 0;
                            do { b = data[q++] & 0xff; l = l << 7 | (b & 0x7f); } while ((b & 0x80) != 0);
                            q += (int) l;
                        } else {
                            int hi = st & 0xF0;
                            q += hi == 0xC0 || hi == 0xD0 ? 1 : 2;
                        }
                    }
                    best = Math.max(best, us);
                    p += 8 + len;
                }
                return best > 0 ? best : 1000000;
            } catch (RuntimeException e) {
                return 1000000;
            }
        }

        private void tell(String event, Object data) {
            List<PlayerListener> l;
            synchronized (listeners) { l = new ArrayList<>(listeners); }
            if (l.isEmpty()) return;
            // (on a thread of their own, as the phones did: games call players back from their listeners)
            new Thread(() -> { for (PlayerListener x : l) x.playerUpdate(this, event, data); }, "player events").start();
        }

        @Override public void realize() throws MediaException { if (state == CLOSED) throw new IllegalStateException(); if (state < REALIZED) state = REALIZED; }
        @Override public void prefetch() throws MediaException { realize(); if (state < PREFETCHED) state = PREFETCHED; }
        @Override public synchronized void start() throws MediaException {
            prefetch();
            if (state == STARTED) return;
            state = STARTED;
            startedAt = System.currentTimeMillis();
            int n = loops < 0 ? 0 : loops;
            if (pcm != null) { if (!muted && level > 0) J2me.platform.playSound(id, scaled(), rate, n); }
            else if (data.length > 0) {
                // MIDI, MP3, AMR...: the phone's own player (its length, when it can tell, for the end-of-media event)
                long l = J2me.platform.playMedia(id, data, type, n, muted ? 0 : level);
                if (l > 0 && length <= 0) length = l;
            }
            tell(PlayerListener.STARTED, 0L);
            if (loops > 0) {
                final long ms = Math.max(1, (length > 0 ? length : 1000000) / 1000) * loops;
                final Thread t = new Thread(() -> {
                    try { Thread.sleep(ms); } catch (InterruptedException e) { return; }
                    synchronized (this) { if (timer != Thread.currentThread() || state != STARTED) return; state = PREFETCHED; timer = null; }
                    tell(PlayerListener.END_OF_MEDIA, length);
                }, "player");
                timer = t;
                t.setDaemon(true);
                t.start();
            }
        }
        private short[] scaled() {
            if (level >= 100) return pcm;
            short[] s = new short[pcm.length];
            for (int i = 0; i < s.length; i++) s[i] = (short) (pcm[i] * level / 100);
            return s;
        }
        @Override public synchronized void stop() {
            if (state != STARTED) return;
            state = PREFETCHED;
            if (timer != null) { timer.interrupt(); timer = null; }
            J2me.platform.stopSound(id);
            tell(PlayerListener.STOPPED, getMediaTime());
        }
        @Override public void deallocate() { stop(); if (state > REALIZED) state = REALIZED; }
        @Override public void close() { if (state == CLOSED) return; stop(); state = CLOSED; tell(PlayerListener.CLOSED, null); }
        @Override public void setTimeBase(TimeBase master) {}
        @Override public TimeBase getTimeBase() { return () -> System.nanoTime() / 1000; }
        @Override public long setMediaTime(long now) { return 0; }
        @Override public long getMediaTime() { return state == STARTED ? (System.currentTimeMillis() - startedAt) * 1000 : 0; }
        @Override public int getState() { return state; }
        @Override public long getDuration() { return length > 0 ? length : TIME_UNKNOWN; }
        @Override public String getContentType() { return type; }
        @Override public void setLoopCount(int count) { if (count == 0) throw new IllegalArgumentException(); loops = count; }
        @Override public void addPlayerListener(PlayerListener l) { if (l != null) synchronized (listeners) { listeners.add(l); } }
        @Override public void removePlayerListener(PlayerListener l) { synchronized (listeners) { listeners.remove(l); } }
        @Override public Control[] getControls() { return new Control[]{this}; }
        @Override public Control getControl(String t) {
            if (t == null) throw new IllegalArgumentException();
            return t.endsWith("VolumeControl") || t.endsWith("ToneControl") ? this : null;
        }
        // VolumeControl, ToneControl
        @Override public void setMute(boolean mute) { muted = mute; J2me.platform.setVolume(id, mute ? 0 : level); if (mute && pcm != null) J2me.platform.stopSound(id); }
        @Override public boolean isMuted() { return muted; }
        @Override public int setLevel(int l) {
            level = Math.max(0, Math.min(100, l));
            if (!muted) J2me.platform.setVolume(id, level);
            tell(PlayerListener.VOLUME_CHANGED, this);
            return level;
        }
        @Override public int getLevel() { return level; }
        @Override public void setSequence(byte[] sequence) {
            pcm = toneSequence(sequence);
            rate = TONE_RATE;
            length = pcm.length * 1000000L / TONE_RATE;
        }
    }
}
