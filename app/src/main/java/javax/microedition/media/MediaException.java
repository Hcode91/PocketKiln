package javax.microedition.media;

/** A player couldn't do what was asked. */
public class MediaException extends Exception {
    public MediaException() {}
    public MediaException(String reason) { super(reason); }
}
