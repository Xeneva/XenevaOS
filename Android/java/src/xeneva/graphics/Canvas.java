/*
 * xeneva.graphics.Canvas -- drawing into a Window: colors are 0xAARRGGBB
 * (alpha blends), text is Roboto at any size, its baseline at y.
 */

package xeneva.graphics;

public final class Canvas {
	private final long h;
	public final int width, height;

	Canvas(long h, int w, int hh) {
		this.h = h;
		this.width = w;
		this.height = hh;
	}

	public void drawRect(int x, int y, int w, int hh, int argb) {
		nRect(h, x, y, w, hh, argb);
	}

	public void drawGradient(int x, int y, int w, int hh, int top, int bottom) {
		nGradient(h, x, y, w, hh, top, bottom);
	}

	public void drawRoundRect(int x, int y, int w, int hh, int r, int argb) {
		nRoundRect(h, x, y, w, hh, r, argb);
	}

	public void drawCircle(float cx, float cy, float r, int argb) {
		nCircle(h, cx, cy, r, argb);
	}

	public void drawRing(float cx, float cy, float r, float width, int argb) {
		nRing(h, cx, cy, r, width, argb);
	}

	/** the x the text ends at */
	public float drawText(String s, float x, float y, float size, int argb) {
		return nText(h, s, x, y, size, argb, true);
	}

	public float measureText(String s, float size) {
		return nText(h, s, 0, 0, size, 0, false);
	}

	private static native void nRect(long h, int x, int y, int w, int hh, int argb);
	private static native void nGradient(long h, int x, int y, int w, int hh, int top, int bottom);
	private static native void nRoundRect(long h, int x, int y, int w, int hh, int r, int argb);
	private static native void nCircle(long h, float cx, float cy, float r, int argb);
	private static native void nRing(long h, float cx, float cy, float r, float width, int argb);
	private static native float nText(long h, String s, float x, float y, float size, int argb, boolean draw);
}
