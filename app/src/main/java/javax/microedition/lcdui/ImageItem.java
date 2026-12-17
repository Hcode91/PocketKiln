package javax.microedition.lcdui;

public class ImageItem extends Item {
    private Image image;
    private String alt;
    public ImageItem(String label, Image img, int layout, String altText) { super(label); image = img; alt = altText; }
    public ImageItem(String label, Image img, int layout, String altText, int appearance) { this(label, img, layout, altText); }
    public Image getImage() { return image; }
    public void setImage(Image i) { image = i; }
    public String getAltText() { return alt; }
    public void setAltText(String s) { alt = s; }
}
