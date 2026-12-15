package javax.microedition.rms;

import com.hcode91.pocketkiln.j2me.J2me;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.TreeMap;

/**
 * A J2ME game's saved data: a numbered list of records, kept as one file per store in the game's save folder and
 * written whenever it changes (so a save is never lost to the app being closed).
 */
public class RecordStore {
    public static final int AUTHMODE_PRIVATE = 0, AUTHMODE_ANY = 1;

    private static final HashMap<String, RecordStore> open = new HashMap<>();

    private final String name;
    private final File file;
    private final TreeMap<Integer, byte[]> records = new TreeMap<>();
    private int nextId = 1, version, opened;
    private long modified;

    private RecordStore(String name, File file) {
        this.name = name;
        this.file = file;
    }

    private static File dir() {
        File d = new File(J2me.platform.saveDir(), "rms");
        d.mkdirs();
        return d;
    }

    /** A store's file: its name made safe for a file name, with a hash so different names can't clash. */
    private static File fileFor(String name) {
        StringBuilder b = new StringBuilder();
        for (char c : name.toCharArray()) b.append(Character.isLetterOrDigit(c) ? c : '_');
        return new File(dir(), b + "-" + Integer.toHexString(name.hashCode()) + ".rms");
    }

    public static synchronized RecordStore openRecordStore(String name, boolean create) throws RecordStoreException {
        if (name == null || name.isEmpty() || name.length() > 32) throw new IllegalArgumentException();
        RecordStore s = open.get(name);
        if (s == null) {
            File f = fileFor(name);
            s = new RecordStore(name, f);
            if (f.exists()) s.load();
            else if (!create) throw new RecordStoreNotFoundException(name);
            else s.save();
            open.put(name, s);
        }
        s.opened++;
        return s;
    }

    public static RecordStore openRecordStore(String name, boolean create, int auth, boolean writable) throws RecordStoreException {
        return openRecordStore(name, create);
    }

    public static RecordStore openRecordStore(String name, String vendor, String suite) throws RecordStoreException {
        return openRecordStore(name, false);
    }

    public static synchronized void deleteRecordStore(String name) throws RecordStoreException {
        RecordStore s = open.get(name);
        if (s != null && s.opened > 0) throw new RecordStoreException("open");
        open.remove(name);
        File f = fileFor(name);
        if (!f.exists()) throw new RecordStoreNotFoundException(name);
        f.delete();
    }

    public static synchronized String[] listRecordStores() {
        List<String> names = new ArrayList<>();
        File[] fs = dir().listFiles();
        if (fs != null) for (File f : fs) {
            if (!f.getName().endsWith(".rms")) continue;
            try (DataInputStream in = new DataInputStream(new FileInputStream(f))) { names.add(in.readUTF()); } catch (IOException ignored) {}
        }
        return names.isEmpty() ? null : names.toArray(new String[0]);
    }

    private void load() throws RecordStoreException {
        try (DataInputStream in = new DataInputStream(new FileInputStream(file))) {
            in.readUTF();
            nextId = in.readInt();
            version = in.readInt();
            modified = in.readLong();
            int n = in.readInt();
            for (int i = 0; i < n; i++) {
                int id = in.readInt();
                byte[] d = new byte[in.readInt()];
                in.readFully(d);
                records.put(id, d);
            }
        } catch (IOException e) {
            throw new RecordStoreException("can't read " + name + ": " + e);
        }
    }

    private void save() throws RecordStoreException {
        File tmp = new File(file.getPath() + ".tmp");
        try (DataOutputStream out = new DataOutputStream(new FileOutputStream(tmp))) {
            out.writeUTF(name);
            out.writeInt(nextId);
            out.writeInt(version);
            out.writeLong(modified);
            out.writeInt(records.size());
            for (java.util.Map.Entry<Integer, byte[]> e : records.entrySet()) {
                out.writeInt(e.getKey());
                out.writeInt(e.getValue().length);
                out.write(e.getValue());
            }
        } catch (IOException e) {
            throw new RecordStoreFullException("can't write " + name + ": " + e);
        }
        if (!tmp.renameTo(file)) { file.delete(); tmp.renameTo(file); }
    }

    private void check() throws RecordStoreNotOpenException { if (opened <= 0) throw new RecordStoreNotOpenException(name); }

    private void changed() throws RecordStoreException {
        version++;
        modified = System.currentTimeMillis();
        save();
    }

    public synchronized void closeRecordStore() throws RecordStoreException {
        check();
        if (--opened == 0) synchronized (RecordStore.class) { open.remove(name); }
    }

    public synchronized String getName() throws RecordStoreNotOpenException { check(); return name; }
    public synchronized int getVersion() throws RecordStoreNotOpenException { check(); return version; }
    public synchronized long getLastModified() throws RecordStoreNotOpenException { check(); return modified; }
    public synchronized int getNumRecords() throws RecordStoreNotOpenException { check(); return records.size(); }
    public synchronized int getNextRecordID() throws RecordStoreNotOpenException { check(); return nextId; }
    public synchronized int getSizeAvailable() throws RecordStoreNotOpenException { check(); return 1 << 20; }

    public synchronized int getSize() throws RecordStoreNotOpenException {
        check();
        int n = 0;
        for (byte[] d : records.values()) n += d.length + 8;
        return n;
    }

    public synchronized int addRecord(byte[] data, int off, int len) throws RecordStoreException {
        check();
        byte[] d = new byte[len];
        if (len > 0) System.arraycopy(data, off, d, 0, len);
        int id = nextId++;
        records.put(id, d);
        changed();
        return id;
    }

    private byte[] rec(int id) throws RecordStoreException {
        check();
        byte[] d = records.get(id);
        if (d == null) throw new InvalidRecordIDException(String.valueOf(id));
        return d;
    }

    public synchronized byte[] getRecord(int id) throws RecordStoreException {
        byte[] d = rec(id);
        return d.length == 0 ? null : d.clone();
    }

    public synchronized int getRecord(int id, byte[] buf, int off) throws RecordStoreException {
        byte[] d = rec(id);
        System.arraycopy(d, 0, buf, off, d.length);
        return d.length;
    }

    public synchronized int getRecordSize(int id) throws RecordStoreException { return rec(id).length; }

    public synchronized void setRecord(int id, byte[] data, int off, int len) throws RecordStoreException {
        rec(id);
        byte[] d = new byte[len];
        if (len > 0) System.arraycopy(data, off, d, 0, len);
        records.put(id, d);
        changed();
    }

    public synchronized void deleteRecord(int id) throws RecordStoreException {
        rec(id);
        records.remove(id);
        changed();
    }

    public void addRecordListener(RecordListener l) {}
    public void removeRecordListener(RecordListener l) {}
    public void setMode(int auth, boolean writable) {}

    public synchronized RecordEnumeration enumerateRecords(RecordFilter f, RecordComparator c, boolean keepUpdated) throws RecordStoreNotOpenException {
        check();
        List<Integer> ids = new ArrayList<>();
        for (java.util.Map.Entry<Integer, byte[]> e : records.entrySet()) if (f == null || f.matches(e.getValue())) ids.add(e.getKey());
        if (c != null) ids.sort((a, b) -> {
            int r = c.compare(records.get(a), records.get(b));
            return r == RecordComparator.PRECEDES ? -1 : r == RecordComparator.FOLLOWS ? 1 : 0;
        });
        return new Records(this, ids);
    }
}
