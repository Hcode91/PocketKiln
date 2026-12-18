package javax.wireless.messaging;

/** A text SMS. */
public interface TextMessage extends Message {
    String getPayloadText();
    void setPayloadText(String data);
}
