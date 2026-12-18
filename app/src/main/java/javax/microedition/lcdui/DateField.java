package javax.microedition.lcdui;

import java.util.Date;
import java.util.TimeZone;

/** A date and/or time on a Form (shown as text). */
public class DateField extends Item {
    public static final int DATE = 1, TIME = 2, DATE_TIME = 3;
    private final int mode;
    private Date date;

    public DateField(String label, int mode) { this(label, mode, null); }
    public DateField(String label, int mode, TimeZone timeZone) { super(label); this.mode = mode; }
    public Date getDate() { return date; }
    public void setDate(Date d) { date = d; }
    public int getInputMode() { return mode; }
    public void setInputMode(int m) {}
    String shownText() { return date == null ? "" : date.toString(); }
}
