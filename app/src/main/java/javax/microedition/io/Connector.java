package javax.microedition.io;

/**
 * Network connections: none. The games reached their makers' servers (scores, downloads) that are long gone; a game
 * sees what it saw on a phone with no network, a failed connection.
 */
public class Connector {
    public static final int READ = 1, WRITE = 2, READ_WRITE = 3;
    private Connector() {}
    public static Connection open(String name) throws java.io.IOException {
        if ("1".equals(System.getenv("KILN_J2ME_TRACE"))) System.err.println("j2me: connection to " + name + " (no network)");
        throw new ConnectionNotFoundException("no network: " + name);
    }
    public static Connection open(String name, int mode) throws java.io.IOException { return open(name); }
    public static Connection open(String name, int mode, boolean timeouts) throws java.io.IOException { return open(name); }
    public static java.io.InputStream openInputStream(String name) throws java.io.IOException { open(name); return null; }
    public static java.io.OutputStream openOutputStream(String name) throws java.io.IOException { open(name); return null; }
    public static java.io.DataInputStream openDataInputStream(String name) throws java.io.IOException { open(name); return null; }
    public static java.io.DataOutputStream openDataOutputStream(String name) throws java.io.IOException { open(name); return null; }
}
