package javax.wireless.messaging;

/** A connection for sending and receiving SMS (Connector.open("sms://...") never makes one here: no network). */
public interface MessageConnection extends javax.microedition.io.Connection {
    String TEXT_MESSAGE = "text", BINARY_MESSAGE = "binary", MULTIPART_MESSAGE = "multipart";
    Message newMessage(String type);
    Message newMessage(String type, String address);
    void send(Message msg) throws java.io.IOException, java.io.InterruptedIOException;
    Message receive() throws java.io.IOException, java.io.InterruptedIOException;
    void setMessageListener(MessageListener l) throws java.io.IOException;
    int numberOfSegments(Message msg);
}
