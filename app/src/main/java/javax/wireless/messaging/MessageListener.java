package javax.wireless.messaging;

/** Told when a message arrives (none do here). */
public interface MessageListener {
    void notifyIncomingMessage(MessageConnection conn);
}
