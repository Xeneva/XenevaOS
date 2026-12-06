/*
 * xeneva.graphics.Window -- a XenevaOS desktop window for a Java program on
 * Android's runtime (libxecanvas, Android/java/jni). Draw on canvas(), then
 * show() the part that changed; poll() the mouse, keys and closing.
 */

package xeneva.graphics;

public final class Window {
	static {
		System.loadLibrary("xecanvas");
	}

	private final long h;
	private final Canvas canvas;
	public final int width, height;
	private final int[] ev = new int[4];

	private Window(long h, int w, int hh) {
		this.h = h;
		this.width = w;
		this.height = hh;
		this.canvas = new Canvas(h, w, hh);
	}

	/** a window of w x h pixels at (x, y) on the screen; null without a desktop */
	public static Window open(String title, int x, int y, int w, int h) {
		long handle = nOpen(title, x, y, w, h);
		return handle == 0 ? null : new Window(handle, w, h);
	}

	public Canvas canvas() {
		return canvas;
	}

	/** the rectangle's pixels are ready to be shown */
	public void show(int x, int y, int w, int h) {
		nUpdate(this.h, x, y, w, h);
	}

	public void showAll() {
		show(0, 0, width, height);
	}

	/** the next event, null when there is none */
	public Event poll() {
		int type = nPoll(h, ev);
		return type == 0 ? null : new Event(type, ev[0], ev[1], ev[2], ev[3]);
	}

	public void moveTo(int x, int y) {
		nMove(h, x, y);
	}

	public int x() {
		return nPosition(h, false);
	}

	public int y() {
		return nPosition(h, true);
	}

	/** pixels (0xAARRGGBB rows, e.g. an android.graphics.Bitmap's) into the window */
	public void blit(int[] px, int x, int y, int w, int h, int stride) {
		nBlit(this.h, px, x, y, w, h, stride);
	}

	public void close() {
		nClose(h);
	}

	private static native long nOpen(String title, int x, int y, int w, int h);
	private static native void nUpdate(long h, int x, int y, int w, int hh);
	private static native int nPoll(long h, int[] ev);
	private static native void nMove(long h, int x, int y);
	private static native int nPosition(long h, boolean y);
	private static native void nBlit(long h, int[] px, int x, int y, int w, int hh, int stride);
	private static native void nClose(long h);
}
