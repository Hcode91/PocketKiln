package javax.microedition.rms;

public interface RecordEnumeration {
    int numRecords();
    boolean hasNextElement();
    boolean hasPreviousElement();
    int nextRecordId() throws InvalidRecordIDException;
    int previousRecordId() throws InvalidRecordIDException;
    byte[] nextRecord() throws RecordStoreException;
    byte[] previousRecord() throws RecordStoreException;
    void reset();
    void rebuild();
    void keepUpdated(boolean k);
    boolean isKeptUpdated();
    void destroy();
}
