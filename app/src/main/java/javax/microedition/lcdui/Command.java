package javax.microedition.lcdui;

/** A J2ME soft-key command (shown nowhere: games here are played full screen). */
public class Command {
    public static final int SCREEN = 1, BACK = 2, CANCEL = 3, OK = 4, HELP = 5, STOP = 6, EXIT = 7, ITEM = 8;
    private final String label, longLabel;
    private final int type, priority;

    public Command(String label, int type, int priority) { this(label, null, type, priority); }
    public Command(String label, String longLabel, int type, int priority) {
        this.label = label; this.longLabel = longLabel; this.type = type; this.priority = priority;
    }
    public String getLabel() { return label; }
    public String getLongLabel() { return longLabel; }
    public int getCommandType() { return type; }
    public int getPriority() { return priority; }
}
