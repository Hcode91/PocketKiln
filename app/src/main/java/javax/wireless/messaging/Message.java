package javax.wireless.messaging;

/** An SMS (the Wireless Messaging API). PocketKiln has no network: sending fails, as on a phone without a SIM. */
public interface Message {
    String getAddress();
    void setAddress(String addr);
    java.util.Date getTimestamp();
}
