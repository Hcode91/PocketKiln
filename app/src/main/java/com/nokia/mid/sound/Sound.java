package com.nokia.mid.sound;

import com.hcode91.pocketkiln.j2me.J2me;

/**
 * Nokia's sound class: a tone, a Nokia ringtone (Smart Messaging "OTT" data, FORMAT_TONE) or a WAV, played by the
 * platform. Ringtones are played the way the phones' buzzers did: square waves at the notes' pitches.
 */
public class Sound {
    public static final int FORMAT_TONE = 1, FORMAT_WAV = 5;
    public static final int SOUND_PLAYING = 0, SOUND_STOPPED = 1, SOUND_UNINITIALIZED = 3;
    static final int RATE = 22050;
    private static int nextId = 1;

    private final int id;
    private short[] pcm;
    private int rate = RATE, state = SOUND_UNINITIALIZED, gain = 255;
    private SoundListener listener;

    public Sound(int freq, long duration) { synchronized (Sound.class) { id = nextId++; } init(freq, duration); }
    public Sound(byte[] data, int type) { synchronized (Sound.class) { id = nextId++; } init(data, type); }

    public void init(int freq, long duration) {
        pcm = Tones.square(freq, (int) Math.min(duration, 60000), RATE);
        rate = RATE;
        state = SOUND_STOPPED;
    }

    public void init(byte[] data, int type) {
        if (data == null) throw new NullPointerException();
        short[] p = null;
        if (type == FORMAT_TONE) p = Tones.ott(data, RATE);
        else if (type == FORMAT_WAV) { int[] r = new int[1]; p = Tones.wav(data, r); rate = r[0]; }
        else throw new IllegalArgumentException("sound format " + type);
        if (type == FORMAT_TONE) rate = RATE;
        if (p == null) throw new IllegalArgumentException("unreadable sound");
        pcm = p;
        state = SOUND_STOPPED;
    }

    /** [loop] times; 0 forever. */
    public void play(int loop) {
        if (state == SOUND_UNINITIALIZED || J2me.platform == null) return;
        short[] p = pcm;
        if (gain < 255) { p = p.clone(); for (int i = 0; i < p.length; i++) p[i] = (short) (p[i] * gain / 255); }
        J2me.platform.playSound(id, p, rate, Math.max(0, loop));
        setState(SOUND_PLAYING);
    }
    public void resume() { play(1); }
    public void stop() { if (J2me.platform != null) J2me.platform.stopSound(id); if (state == SOUND_PLAYING) setState(SOUND_STOPPED); }
    public void release() { stop(); state = SOUND_UNINITIALIZED; }
    public int getState() { return state; }
    public void setGain(int g) { gain = Math.max(0, Math.min(255, g)); }
    public int getGain() { return gain; }
    public void setSoundListener(SoundListener l) { listener = l; }
    public static int getConcurrentSoundCount(int type) { return 1; }
    public static int[] getSupportedFormats() { return new int[] {FORMAT_TONE, FORMAT_WAV}; }

    private void setState(int s) {
        state = s;
        SoundListener l = listener;
        if (l != null) try { l.soundStateChanged(this, s); } catch (Throwable ignored) {}
    }
}
