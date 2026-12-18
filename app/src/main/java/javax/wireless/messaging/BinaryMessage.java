package javax.wireless.messaging;

/** A binary SMS. */
public interface BinaryMessage extends Message {
    byte[] getPayloadData();
    void setPayloadData(byte[] data);
}
