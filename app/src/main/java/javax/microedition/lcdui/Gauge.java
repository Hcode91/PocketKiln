package javax.microedition.lcdui;

/** A bar showing a value (on a Form, shown as text), or an Alert's activity indicator. */
public class Gauge extends Item {
    public static final int INDEFINITE = -1, CONTINUOUS_IDLE = 0, INCREMENTAL_IDLE = 1, CONTINUOUS_RUNNING = 2, INCREMENTAL_UPDATING = 3;
    private final boolean interactive;
    private int max, value;

    public Gauge(String label, boolean interactive, int maxValue, int initialValue) {
        super(label);
        this.interactive = interactive;
        max = maxValue;
        value = initialValue;
    }
    public void setValue(int v) { value = max > 0 ? Math.max(0, Math.min(max, v)) : v; }
    public int getValue() { return value; }
    public void setMaxValue(int m) { max = m; setValue(value); }
    public int getMaxValue() { return max; }
    public boolean isInteractive() { return interactive; }
    String shownText() { return max > 0 ? value * 100 / max + "%" : ""; }
}
