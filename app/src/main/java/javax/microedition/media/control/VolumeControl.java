package javax.microedition.media.control;

/** A player's volume: 0 to 100, and muting. */
public interface VolumeControl extends javax.microedition.media.Control {
    void setMute(boolean mute);
    boolean isMuted();
    int setLevel(int level);
    int getLevel();
}
