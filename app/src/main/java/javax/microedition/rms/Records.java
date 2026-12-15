package javax.microedition.rms;

import java.util.List;

/** The records of a store, in order. */
final class Records implements RecordEnumeration {
    private final RecordStore store;
    private final List<Integer> ids;
    private int at;

    Records(RecordStore store, List<Integer> ids) { this.store = store; this.ids = ids; }

    @Override public int numRecords() { return ids.size(); }
    @Override public boolean hasNextElement() { return at < ids.size(); }
    @Override public boolean hasPreviousElement() { return at > 0; }
    @Override public int nextRecordId() throws InvalidRecordIDException { if (at >= ids.size()) throw new InvalidRecordIDException(); return ids.get(at++); }
    @Override public int previousRecordId() throws InvalidRecordIDException { if (at <= 0) throw new InvalidRecordIDException(); return ids.get(--at); }
    @Override public byte[] nextRecord() throws RecordStoreException { return store.getRecord(nextRecordId()); }
    @Override public byte[] previousRecord() throws RecordStoreException { return store.getRecord(previousRecordId()); }
    @Override public void reset() { at = 0; }
    @Override public void rebuild() {}
    @Override public void keepUpdated(boolean k) {}
    @Override public boolean isKeptUpdated() { return false; }
    @Override public void destroy() {}
}
