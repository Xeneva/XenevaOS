/*
 * FrameworkDemo -- Android's framework on XenevaOS: a Java program under
 * app_process (apprun.elf) drawing with Android's own graphics
 * (android.graphics: Skia through hwui, Android's fonts) and Android's own
 * UI toolkit (android.widget views, under the system context), shown in a
 * XenevaOS window.
 *
 *   apprun.elf xeneva.demo.FrameworkDemo [--frames N]
 */

package xeneva.demo;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Looper;
import android.util.Log;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import xeneva.graphics.Event;
import xeneva.graphics.Window;

public final class FrameworkDemo {
	static final String TAG = "FrameworkDemo";
	static final int W = 640, H = 420, TITLE = 40, VIEWS_X = 340;

	/** a context of the "android" package, as the system process has one */
	static Context systemContext() throws Exception {
		Class<?> at = Class.forName("android.app.ActivityThread");
		Object thread = at.getMethod("systemMain").invoke(null);
		return (Context) at.getMethod("getSystemContext").invoke(thread);
	}

	public static void main(String[] args) throws Exception {
		long maxFrames = -1;
		for (int i = 0; i + 1 < args.length; i++)
			if (args[i].equals("--frames"))
				maxFrames = Long.parseLong(args[i + 1]);
		Looper.prepareMainLooper();
		Log.i(TAG, "Android " + Build.VERSION.RELEASE + " (SDK " + Build.VERSION.SDK_INT + ") on XenevaOS");
		System.out.println("[fw] Android " + Build.VERSION.RELEASE + " SDK " + Build.VERSION.SDK_INT + ", "
						   + Build.MANUFACTURER + " " + Build.MODEL);

		Bitmap bm = Bitmap.createBitmap(W, H, Bitmap.Config.ARGB_8888);
		Canvas c = new Canvas(bm);
		Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
		System.out.println("[fw] android.graphics ready, typeface " + Typeface.DEFAULT);

		/* Android widgets: a layout of real views, drawn in software */
		View views = null;
		try {
			Context ctx = systemContext();
			System.out.println("[fw] system context: " + ctx.getPackageName() + ", density "
							   + ctx.getResources().getDisplayMetrics().density);
			LinearLayout ll = new LinearLayout(ctx);
			ll.setOrientation(LinearLayout.VERTICAL);
			ll.setPadding(20, 20, 20, 20);
			ll.setBackgroundColor(0xFFF1F3F4);
			TextView title = new TextView(ctx);
			title.setText("android.widget");
			title.setTextSize(22);
			title.setTextColor(0xFF202124);
			TextView body = new TextView(ctx);
			body.setText("TextView, Button and LinearLayout from Android's framework, "
						 + "laid out and drawn by Android, shown by XenevaOS.");
			body.setTextColor(0xFF5F6368);
			body.setTextSize(14);
			Button button = new Button(ctx);
			button.setText("A real Button");
			ll.addView(title);
			ll.addView(body);
			ll.addView(button);
			ll.setGravity(Gravity.TOP);
			int ws = View.MeasureSpec.makeMeasureSpec(W - VIEWS_X - 16, View.MeasureSpec.EXACTLY);
			int hs = View.MeasureSpec.makeMeasureSpec(H - TITLE - 16, View.MeasureSpec.EXACTLY);
			ll.measure(ws, hs);
			ll.layout(0, 0, ll.getMeasuredWidth(), ll.getMeasuredHeight());
			views = ll;
			System.out.println("[fw] views laid out: " + ll.getMeasuredWidth() + "x" + ll.getMeasuredHeight());
		} catch (Throwable t) {
			Log.e(TAG, "views", t);
			System.out.println("[fw] views unavailable: " + t);
			for (Throwable x = t; x != null; x = x.getCause())
				for (StackTraceElement e : x.getStackTrace())
					System.out.println("[fw]   at " + e);
		}

		Window win = Window.open("Android framework", 160, 110, W, H);
		if (win == null) {
			System.out.println("[fw] no window: is the desktop running?");
			return;
		}
		System.out.println("[fw] FrameworkDemo window " + W + "x" + H);
		int[] px = new int[W * H];
		long t0 = System.nanoTime();
		int clicks = 0, lastButtons = 0;
		for (long frame = 0; maxFrames < 0 || frame < maxFrames; frame++) {
			for (Event e; (e = win.poll()) != null;) {
				if (e.type == Event.CLOSED) {
					win.close();
					return;
				}
				if (e.type == Event.MOUSE) {
					if (e.leftDown() && (lastButtons & 1) == 0) {
						if (e.y < TITLE && e.x > W - 40) {
							win.close();
							return;
						}
						clicks++;
					}
					lastButtons = e.buttons;
				}
			}
			float t = (System.nanoTime() - t0) / 1e9f;

			/* everything below is android.graphics */
			p.setShader(new LinearGradient(0, 0, 0, H, 0xFFE8F0FE, 0xFFE6F4EA, Shader.TileMode.CLAMP));
			c.drawRect(0, 0, W, H, p);
			p.setShader(null);
			p.setColor(0xFF202124);
			c.drawRect(0, 0, W, TITLE, p);
			p.setColor(0xFF3DDC84);
			c.drawRect(0, TITLE - 3, W, TITLE, p);
			p.setColor(Color.WHITE);
			p.setTextSize(18);
			p.setTypeface(Typeface.DEFAULT);
			c.drawText("Android framework on XenevaOS", 16, 26, p);
			p.setColor(0xFF5F6368);
			c.drawCircle(W - 22, 20, 10, p);

			p.setColor(0xFF202124);
			p.setTextSize(30);
			p.setTypeface(Typeface.create(Typeface.DEFAULT, Typeface.BOLD));
			c.drawText("android.graphics", 20, TITLE + 46, p);
			p.setTypeface(Typeface.DEFAULT);
			p.setTextSize(15);
			p.setColor(0xFF5F6368);
			c.drawText("Skia via hwui, Android's fonts, app_process", 20, TITLE + 72, p);
			c.drawText("Android " + Build.VERSION.RELEASE + " (SDK " + Build.VERSION.SDK_INT + ")", 20, TITLE + 94, p);
			c.drawText("clicks " + clicks, 20, TITLE + 116, p);

			/* a spinning Android-green star of Bezier curves, and arcs */
			c.save();
			c.translate(160, 300);
			c.rotate(t * 40);
			Path star = new Path();
			for (int i = 0; i < 10; i++) {
				double a = Math.PI * i / 5, r = (i % 2 == 0) ? 70 : 30;
				float x = (float) (Math.cos(a) * r), y = (float) (Math.sin(a) * r);
				if (i == 0)
					star.moveTo(x, y);
				else
					star.lineTo(x, y);
			}
			star.close();
			p.setColor(0xFF3DDC84);
			c.drawPath(star, p);
			c.restore();
			p.setStyle(Paint.Style.STROKE);
			p.setStrokeWidth(6);
			p.setStrokeCap(Paint.Cap.ROUND);
			p.setColor(0xFF4285F4);
			c.drawArc(new RectF(60, 200, 260, 400), t * 120, 100, false, p);
			p.setStyle(Paint.Style.FILL);

			if (views != null) {
				c.save();
				c.translate(VIEWS_X, TITLE + 8);
				views.draw(c);
				c.restore();
			}

			bm.getPixels(px, 0, W, 0, 0, W, H);
			win.blit(px, 0, 0, W, H, W);
			win.showAll();
			Thread.sleep(40);
		}
		win.close();
		System.out.println("[fw] FrameworkDemo done");
	}
}
