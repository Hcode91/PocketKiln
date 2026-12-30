package com.hcode91.pocketkiln.relic;

import android.media.AudioAttributes;
import android.media.MediaPlayer;
import android.media.SoundPool;

import java.io.IOException;

/** Sound and music files a ShiVa game had Android's players play: SoundPool for sounds, one MediaPlayer for music. Called on the game's thread. */
final class EngineSounds {
    private SoundPool pool;
    private MediaPlayer music;
    private boolean musicOn, musicHeld;

    synchronized int run(String op, int id, String path, float volume, boolean loop, float pitch) {
        try {
            if (path.startsWith("file://")) path = path.substring(7);
            switch (op) {
                case "sound_load": return pool().load(path, 1);
                case "sound_unload": pool().unload(id); return 0;
                case "sound_play": return pool().play(id, volume, volume, (int) (255 * Math.max(0, Math.min(1, pitch))), loop ? -1 : 0, 1);
                case "sound_pause": pool().pause(id); return 0;
                case "sound_resume": pool().resume(id); return 0;
                case "sound_stop": pool().stop(id); return 0;
                case "sound_volume": pool().setVolume(id, volume, volume); return 0;
                case "sound_pitch": pool().setRate(id, Math.max(0.5f, Math.min(2, pitch))); return 0;
                case "sound_loop": pool().setLoop(id, loop ? -1 : 0); return 0;
                case "sound_shutdown": if (pool != null) { pool.release(); pool = null; } return 0;
                case "music_play": return play(path, volume, loop) ? 0 : -1;
                case "music_stop": stop(); return 0;
                case "music_pause": if (music != null) music.pause(); musicOn = false; return 0;
                case "music_resume": if (music != null) { music.start(); musicOn = true; } return 0;
                case "music_volume": if (music != null) music.setVolume(volume, volume); return 0;
                case "pause_all":
                    if (pool != null) pool.autoPause();
                    if (music != null && musicOn) { music.pause(); musicHeld = true; }
                    return 0;
                case "resume_all":
                    if (pool != null) pool.autoResume();
                    if (music != null && musicHeld) music.start();
                    musicHeld = false;
                    return 0;
                default: return 0;
            }
        } catch (RuntimeException e) {
            android.util.Log.w("PocketKiln", "sound: " + op + " " + path + ": " + e);
            return -1;
        }
    }

    private SoundPool pool() {
        if (pool == null) pool = new SoundPool.Builder().setMaxStreams(16).setAudioAttributes(new AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_GAME).setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION).build()).build();
        return pool;
    }

    private boolean play(String path, float volume, boolean loop) {
        stop();
        MediaPlayer p = new MediaPlayer();
        try {
            p.setDataSource(path);
            p.prepare();
        } catch (IOException | RuntimeException e) {
            android.util.Log.w("PocketKiln", "music " + path + ": " + e);
            p.release();
            return false;
        }
        p.setLooping(loop);
        p.setVolume(volume, volume);
        p.start();
        music = p;
        musicOn = true;
        return true;
    }

    private void stop() {
        if (music != null) music.release();
        music = null;
        musicOn = musicHeld = false;
    }

    synchronized void close() {
        stop();
        if (pool != null) pool.release();
        pool = null;
    }
}
