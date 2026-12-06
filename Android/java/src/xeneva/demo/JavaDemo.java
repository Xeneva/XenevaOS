/*
 * JavaDemo -- a Java application on Android's runtime (ART) with a XenevaOS
 * window: its own title bar (drag it, close it), the runtime it runs on, a
 * clock, and balls whose physics are Java code. Click to add a ball.
 *
 *   artrun.elf xeneva.demo.JavaDemo [--frames N]
 */

package xeneva.demo;

import java.time.LocalTime;
import java.time.format.DateTimeFormatter;
import java.util.ArrayList;
import java.util.List;
import xeneva.graphics.Canvas;
import xeneva.graphics.Event;
import xeneva.graphics.Window;

public final class JavaDemo {
	static final int W = 600, H = 400, TITLE = 36, PANEL_X = 360, STATUS = H - 42;
	static final int BG_TOP = 0xFFFFF8F1, BG_BOTTOM = 0xFFFDEBD8;
	static final int ACCENT = 0xFFE76F00; /* Java orange */
	static final int TEXT = 0xFF202124, MUTED = 0xFF5F6368;

	static final class Ball {
		float x, y, vx, vy, r;
		int color;
	}

	static final List<Ball> balls = new ArrayList<>();
	static int clicks;
	static String lastKey = "";
	static boolean closeHover;

	static void addBall(float x, float y, int seed) {
		Ball b = new Ball();
		b.x = x;
		b.y = y;
		b.r = 9 + (seed * 7) % 10;
		b.vx = (float) Math.cos(seed * 1.7) * 120;
		b.vy = (float) Math.sin(seed * 2.3) * 120 - 40;
		int[] palette = {0xFFE76F00, 0xFF5382A1, 0xFF3DDC84, 0xFFEA4335, 0xFFFBBC04};
		b.color = palette[seed % palette.length];
		balls.add(b);
	}

	static void step(float dt) {
		float left = PANEL_X + 14, right = W - 14, top = TITLE + 14, bottom = STATUS - 10;
		for (Ball b : balls) {
			b.vy += 300 * dt; /* gravity */
			b.x += b.vx * dt;
			b.y += b.vy * dt;
			if (b.x - b.r < left) { b.x = left + b.r; b.vx = -b.vx; }
			if (b.x + b.r > right) { b.x = right - b.r; b.vx = -b.vx; }
			if (b.y - b.r < top) { b.y = top + b.r; b.vy = -b.vy; }
			if (b.y + b.r > bottom) { b.y = bottom - b.r; b.vy = -b.vy * 0.92f; }
		}
	}

	static void drawTitle(Canvas c) {
		c.drawRect(0, 0, W, TITLE - 3, 0xFF2B2B2B);
		c.drawRect(0, TITLE - 3, W, 3, ACCENT);
		c.drawCircle(20, 17, 7, ACCENT);
		c.drawText("Java on ART  -  XenevaOS", 36, 23, 17, 0xFFFFFFFF);
		c.drawCircle(W - 22, 17, 9, closeHover ? 0xFFE5484D : 0xFF5F6368);
		c.drawText("x", W - 26, 22, 15, 0xFFFFFFFF);
	}

	static void drawInfo(Canvas c) {
		c.drawGradient(0, TITLE, PANEL_X, STATUS - TITLE, BG_TOP, BG_BOTTOM);
		c.drawText("Hello from Java!", 24, TITLE + 56, 34, TEXT);
		c.drawText("Bytecode on Android's own runtime,", 24, TITLE + 92, 18, MUTED);
		c.drawText("drawing through a XenevaOS window.", 24, TITLE + 114, 18, MUTED);
		Runtime rt = Runtime.getRuntime();
		String[] lines = {
			System.getProperty("java.vm.name") + " " + System.getProperty("java.vm.version"),
			System.getProperty("os.name") + " " + System.getProperty("os.version"),
			rt.availableProcessors() + " CPUs, heap " + ((rt.totalMemory() - rt.freeMemory()) >> 10)
				+ " KiB used",
			"threads " + Thread.activeCount() + ", balls " + balls.size(),
		};
		for (int i = 0; i < lines.length; i++)
			c.drawText(lines[i], 24, TITLE + 160 + 24 * i, 18, TEXT);
	}

	static void drawClock(Canvas c) {
		String t = LocalTime.now().format(DateTimeFormatter.ofPattern("HH:mm:ss"));
		c.drawGradient(24, STATUS - 76, 220, 44, BG_BOTTOM, BG_BOTTOM);
		c.drawText(t + " UTC", 24, STATUS - 44, 30, ACCENT);
	}

	static void drawBalls(Canvas c) {
		c.drawGradient(PANEL_X, TITLE, W - PANEL_X, STATUS - TITLE, 0xFFF3F6FA, 0xFFE6ECF3);
		c.drawRoundRect(PANEL_X + 8, TITLE + 8, W - PANEL_X - 16, STATUS - TITLE - 12, 12, 0x14000000);
		for (Ball b : balls)
			c.drawCircle(b.x, b.y, b.r, b.color);
	}

	static void drawStatus(Canvas c) {
		c.drawRect(0, STATUS, W, H - STATUS, 0xFFFFFFFF);
		c.drawRect(0, STATUS, W, 1, 0xFFE0E0E0);
		String s = "clicks " + clicks + (lastKey.isEmpty() ? "    click to add a ball" : "    key " + lastKey);
		c.drawText(s, 24, STATUS + 27, 17, MUTED);
	}

	public static void main(String[] args) throws Exception {
		long maxFrames = -1;
		for (int i = 0; i + 1 < args.length; i++)
			if (args[i].equals("--frames"))
				maxFrames = Long.parseLong(args[i + 1]);

		Window win = Window.open("Java on ART", 200, 140, W, H);
		if (win == null) {
			System.out.println("[java] no window: is the desktop running?");
			return;
		}
		System.out.println("[java] JavaDemo window " + W + "x" + H);
		Canvas c = win.canvas();
		for (int i = 0; i < 6; i++)
			addBall(PANEL_X + 40 + i * 30, TITLE + 60 + (i % 3) * 30, i + 1);
		drawTitle(c);
		drawInfo(c);
		drawClock(c);
		drawBalls(c);
		drawStatus(c);
		win.showAll();

		boolean dragging = false;
		int dragX = 0, dragY = 0, lastButtons = 0;
		long last = System.nanoTime(), lastSecond = 0;
		for (long frame = 0; maxFrames < 0 || frame < maxFrames; frame++) {
			boolean status = false, title = false, info = false;
			for (Event e; (e = win.poll()) != null;) {
				if (e.type == Event.CLOSED) {
					win.close();
					return;
				}
				if (e.type == Event.KEY) {
					lastKey = Integer.toString(e.key);
					status = true;
				} else if (e.type == Event.MOUSE) {
					boolean pressed = e.leftDown() && (lastButtons & 1) == 0;
					boolean onClose = Math.hypot(e.x - (W - 22), e.y - 17) <= 10;
					if (onClose != closeHover) {
						closeHover = onClose;
						title = true;
					}
					if (pressed && onClose) {
						win.close();
						System.out.println("[java] JavaDemo closed");
						return;
					}
					if (pressed && e.y < TITLE) {
						dragging = true;
						dragX = e.x;
						dragY = e.y;
					} else if (pressed) {
						clicks++;
						addBall(e.x > PANEL_X ? e.x : PANEL_X + 60, Math.max(e.y, TITLE + 30), clicks + 7);
						status = info = true;
					}
					if (dragging && e.leftDown())
						win.moveTo(win.x() + e.x - dragX, win.y() + e.y - dragY);
					if (!e.leftDown())
						dragging = false;
					lastButtons = e.buttons;
				}
			}
			long now = System.nanoTime();
			float dt = Math.min((now - last) / 1e9f, 0.05f);
			last = now;
			step(dt);
			drawBalls(c);
			win.show(PANEL_X, TITLE, W - PANEL_X, STATUS - TITLE);
			if (now / 1_000_000_000L != lastSecond) {
				lastSecond = now / 1_000_000_000L;
				drawClock(c);
				info = true;
			}
			if (info) {
				drawInfo(c);
				drawClock(c);
				win.show(0, TITLE, PANEL_X, STATUS - TITLE);
			}
			if (status) {
				drawStatus(c);
				win.show(0, STATUS, W, H - STATUS);
			}
			if (title) {
				drawTitle(c);
				win.show(0, 0, W, TITLE);
			}
			Thread.sleep(33);
		}
		win.close();
		System.out.println("[java] JavaDemo done");
	}
}
