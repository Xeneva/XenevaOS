/*
 * xeneva.apphost.AppHost -- runs a real Android application package (APK)
 * on XenevaOS without system_server or SurfaceFlinger.
 *
 *   apprun.elf xeneva.apphost.AppHost APK [ACTIVITY] [--size WxH] [--dpi N]
 *                                         [--view URI|PATH] [--headless] [--ticks N]
 *
 * Android's own ActivityThread does the work an app process does: this
 * plays system_server's part around it. It binds the application (the
 * APK's LoadedApk, its Application, its content providers), then launches,
 * starts and resumes the activity the way the activity manager's
 * transactions would. The services the framework asks for answer from
 * stand-ins in this process (Services): window manager, display manager,
 * activity task manager...
 *
 * The activity's window gets a real ViewRootImpl (layout, invalidation,
 * input stages, Choreographer frames); with no SurfaceFlinger it has no
 * Surface, so this draws the window's view tree itself, in software
 * (Skia), into a XenevaOS desktop window whenever the tree changed. Mouse
 * input becomes touch events, keyboard scancodes Android key events, both
 * through the ViewRootImpl. Activities the APK starts in itself stack up
 * here; finishing the last one ends the program.
 *
 * --headless: no desktop window; after --ticks frames (default 150) the
 * last frame is printed to the console as a base64 PNG ("[shot]" lines).
 */

package xeneva.apphost;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.ComponentInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.ProviderInfo;
import android.content.res.Configuration;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.IInterface;
import android.os.LocaleList;
import android.os.Looper;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Base64;
import java.util.Locale;
import xeneva.graphics.Event;
import xeneva.graphics.Window;

public final class AppHost {
	static final String TAG = "AppHost";
	static final int BAR = 28; /* the title bar above the activity */

	static int W = 480, H = 680, DPI = 160;
	static boolean headless;
	static boolean strokes; /* --strokes: scripted touch strokes (a test of the input path) */
	static String view; /* --view URI|PATH: the first activity gets ACTION_VIEW of it */
	static final ArrayList<float[]> taps = new ArrayList<>(); /* --tap X,Y: scripted taps */
	static long maxTicks = -1;

	static Object thread; /* android.app.ActivityThread */
	static PackageInfo pkg;
	static String label;
	static Configuration config;
	static Object displayInfo;

	/* the activities, the top one shown */
	static final class Rec {
		Object r; /* ActivityThread.ActivityClientRecord */
		Activity activity;
		IBinder token;
		String name;
	}
	static final ArrayList<Rec> stack = new ArrayList<>();
	static int ident;

	static Window win;
	static Bitmap bitmap;
	static Canvas canvas;
	static int[] pixels;
	static Handler main;
	static boolean redraw = true;
	static long ticks;
	static long drawnFrames;
	static boolean shownLaidOut;

	static void say(String s) {
		System.out.println("[apphost] " + s);
	}

	/* milliseconds since this process started (launch timing) */
	static String since() {
		return " (" + (SystemClock.uptimeMillis() - Process.getStartUptimeMillis()) + " ms)";
	}

	static void trace(String what, Throwable t) {
		say(what + ": " + t);
		Log.e(TAG, what, t);
		int depth = 0;
		for (Throwable x = t; x != null && depth < 6; x = x.getCause(), depth++) {
			if (x != t)
				say("caused by " + x);
			StackTraceElement[] st = x.getStackTrace();
			for (int i = 0; i < st.length && i < 32; i++)
				say("    at " + st[i]);
		}
	}

	/* ---- reflection ---- */

	static Field field(Class<?> c, String name) throws NoSuchFieldException {
		for (Class<?> k = c; k != null; k = k.getSuperclass()) {
			try {
				Field f = k.getDeclaredField(name);
				f.setAccessible(true);
				return f;
			} catch (NoSuchFieldException e) {
			}
		}
		throw new NoSuchFieldException(c.getName() + "." + name);
	}

	static Object get(Object o, String name) throws Exception {
		return field(o.getClass(), name).get(o);
	}

	static void set(Object o, String name, Object v) {
		try {
			field(o.getClass(), name).set(o, v);
		} catch (Throwable e) {
			say("cannot set " + name + ": " + e);
		}
	}

	static Method method(Class<?> c, String name, int nargs) throws NoSuchMethodException {
		for (Class<?> k = c; k != null; k = k.getSuperclass())
			for (Method m : k.getDeclaredMethods())
				if (m.getName().equals(name) && m.getParameterTypes().length == nargs) {
					m.setAccessible(true);
					return m;
				}
		throw new NoSuchMethodException(c.getName() + "." + name + "/" + nargs);
	}

	static Object call(Object o, String name, Object... args) throws Throwable {
		try {
			return method(o.getClass(), name, args.length).invoke(o, args);
		} catch (java.lang.reflect.InvocationTargetException e) {
			throw e.getCause();
		}
	}

	static Object callStatic(Class<?> c, String name, Object... args) throws Throwable {
		try {
			return method(c, name, args.length).invoke(null, args);
		} catch (java.lang.reflect.InvocationTargetException e) {
			throw e.getCause();
		}
	}

	static Object make(String cls) throws Exception {
		Constructor<?> k = Class.forName(cls).getDeclaredConstructor();
		k.setAccessible(true);
		return k.newInstance();
	}

	static int constant(String cls, String name, int fallback) {
		try {
			return Class.forName(cls).getField(name).getInt(null);
		} catch (Throwable e) {
			return fallback;
		}
	}

	static <T> T arg(Object[] args, Class<T> type) {
		if (args != null)
			for (Object a : args)
				if (type.isInstance(a))
					return type.cast(a);
		return null;
	}

	static Object argOf(Object[] args, String cls) {
		if (args != null)
			for (Object a : args)
				if (a != null && a.getClass().getName().equals(cls))
					return a;
		return null;
	}

	/* ---- the display and its configuration ---- */

	static Configuration makeConfig() throws Exception {
		Configuration c = new Configuration();
		c.setToDefaults();
		c.densityDpi = DPI;
		c.screenWidthDp = W * 160 / DPI;
		c.screenHeightDp = H * 160 / DPI;
		c.smallestScreenWidthDp = Math.min(c.screenWidthDp, c.screenHeightDp);
		c.orientation = H >= W ? Configuration.ORIENTATION_PORTRAIT : Configuration.ORIENTATION_LANDSCAPE;
		c.screenLayout = Configuration.SCREENLAYOUT_SIZE_NORMAL | Configuration.SCREENLAYOUT_LONG_NO
			| Configuration.SCREENLAYOUT_LAYOUTDIR_LTR | Configuration.SCREENLAYOUT_ROUND_NO;
		c.touchscreen = Configuration.TOUCHSCREEN_FINGER;
		c.keyboard = Configuration.KEYBOARD_QWERTY;
		c.keyboardHidden = Configuration.KEYBOARDHIDDEN_NO;
		c.hardKeyboardHidden = Configuration.HARDKEYBOARDHIDDEN_NO;
		c.navigation = Configuration.NAVIGATION_NONAV;
		c.navigationHidden = Configuration.NAVIGATIONHIDDEN_YES;
		c.uiMode = Configuration.UI_MODE_TYPE_NORMAL | Configuration.UI_MODE_NIGHT_NO;
		c.fontScale = 1f;
		c.setLocales(new LocaleList(Locale.US));
		Object wc = field(Configuration.class, "windowConfiguration").get(c);
		Rect bounds = new Rect(0, 0, W, H);
		for (String m : new String[] {"setBounds", "setAppBounds", "setMaxBounds"}) {
			try {
				wc.getClass().getMethod(m, Rect.class).invoke(wc, bounds);
			} catch (Throwable e) {
				say("windowConfiguration." + m + ": " + e);
			}
		}
		try {
			call(wc, "setWindowingMode", 1 /* WINDOWING_MODE_FULLSCREEN */);
			call(wc, "setDisplayWindowingMode", 1);
		} catch (Throwable e) {
		}
		return c;
	}

	static Object makeDisplayInfo() throws Exception {
		Object d = make("android.view.DisplayInfo");
		Class<?> modeClass = Class.forName("android.view.Display$Mode");
		Object mode = modeClass.getConstructor(int.class, int.class, int.class, float.class).newInstance(1, W, H, 60f);
		Object modes = java.lang.reflect.Array.newInstance(modeClass, 1);
		java.lang.reflect.Array.set(modes, 0, mode);
		set(d, "displayId", 0);
		set(d, "layerStack", 0);
		set(d, "type", 1); /* TYPE_INTERNAL */
		set(d, "name", "XenevaOS");
		set(d, "uniqueId", "local:xeneva0");
		set(d, "appWidth", W);
		set(d, "appHeight", H);
		set(d, "logicalWidth", W);
		set(d, "logicalHeight", H);
		set(d, "smallestNominalAppWidth", Math.min(W, H));
		set(d, "smallestNominalAppHeight", Math.min(W, H));
		set(d, "largestNominalAppWidth", Math.max(W, H));
		set(d, "largestNominalAppHeight", Math.max(W, H));
		set(d, "rotation", 0);
		set(d, "modeId", 1);
		set(d, "defaultModeId", 1);
		set(d, "userPreferredModeId", 1);
		set(d, "renderFrameRate", 60f);
		set(d, "supportedModes", modes);
		set(d, "appsSupportedModes", modes);
		set(d, "supportedColorModes", new int[] {0});
		set(d, "colorMode", 0);
		set(d, "logicalDensityDpi", DPI);
		set(d, "physicalXDpi", (float) DPI);
		set(d, "physicalYDpi", (float) DPI);
		set(d, "presentationDeadlineNanos", 16_666_666L);
		set(d, "state", 2); /* Display.STATE_ON */
		set(d, "committedState", 2);
		set(d, "brightnessMinimum", 0f);
		set(d, "brightnessMaximum", 1f);
		set(d, "brightnessDefault", 0.5f);
		set(d, "ownerPackageName", "");
		return d;
	}

	static Object copyDisplayInfo() {
		try {
			Class<?> c = displayInfo.getClass();
			return c.getConstructor(c).newInstance(displayInfo);
		} catch (Throwable e) {
			return displayInfo;
		}
	}

	/* ---- system_server's answers ---- */

	static void answers() {
		final int added = constant("android.view.WindowManagerGlobal", "ADD_FLAG_APP_VISIBLE", 2)
			| constant("android.view.WindowManagerGlobal", "ADD_FLAG_IN_TOUCH_MODE", 1);
		final Rect full = new Rect(0, 0, W, H);

		/* the window manager: every window gets its frame (its own size and
		 * place, by its layout parameters) and an input channel (events come
		 * from here, through the ViewRootImpl, not through it) */
		Services.Answer add = (m, a) -> {
			Object insets = argOf(a, "android.view.InsetsState");
			if (insets != null)
				call(insets, "setDisplayFrame", new Rect(full));
			float[] scale = arg(a, float[].class);
			if (scale != null && scale.length > 0)
				scale[0] = 1f;
			Object channel = argOf(a, "android.view.InputChannel");
			if (channel != null) {
				Object[] pair = (Object[]) callStatic(Class.forName("android.view.InputChannel"),
													 "openInputChannelPair", "apphost");
				call(pair[1], "copyTo", channel);
				channels.add(pair[0]);
				channels.add(pair[1]);
			}
			WindowManager.LayoutParams lp = arg(a, WindowManager.LayoutParams.class);
			if (a[0] instanceof IInterface && lp != null)
				frames.put(((IInterface) a[0]).asBinder(), frameFor(lp, lp.width, lp.height));
			return added;
		};
		Services.answer("android.view.IWindowSession.remove", (m, a) -> {
			if (a[0] instanceof IInterface)
				frames.remove(((IInterface) a[0]).asBinder());
			redraw = true;
			return null;
		});
		Services.answer("android.view.IWindowSession.addToDisplay", add);
		Services.answer("android.view.IWindowSession.addToDisplayAsUser", add);
		Services.answer("android.view.IWindowSession.relayout", (m, a) -> {
			Object res = argOf(a, "android.view.WindowRelayoutResult");
			WindowManager.LayoutParams lp = arg(a, WindowManager.LayoutParams.class);
			Rect f = lp != null ? frameFor(lp, (Integer) a[2], (Integer) a[3]) : new Rect(full);
			if (a[0] instanceof IInterface)
				frames.put(((IInterface) a[0]).asBinder(), f);
			redraw = true;
			if (res != null) {
				Object wf = get(res, "frames");
				((Rect) get(wf, "frame")).set(f);
				((Rect) get(wf, "displayFrame")).set(full);
				((Rect) get(wf, "parentFrame")).set(full);
				set(wf, "compatScale", 1f);
				call(get(res, "mergedConfiguration"), "setConfiguration", config, config);
				call(get(res, "insetsState"), "setDisplayFrame", new Rect(full));
			}
			return 0;
		});

		/* the display manager: one display, the window's size */
		Services.answer("android.hardware.display.IDisplayManager.getDisplayInfo",
						(m, a) -> ((Integer) a[0]) == 0 ? copyDisplayInfo() : null);
		Services.answer("android.hardware.display.IDisplayManager.getDisplayIds", (m, a) -> new int[] {0});

		/* the activity task manager: activities of this APK start here */
		Services.answer("android.app.IActivityTaskManager.startActivity", (m, a) -> {
			Intent intent = arg(a, Intent.class);
			ActivityInfo ai = resolve(intent);
			if (ai == null) {
				say("no activity here for " + intent);
				return constant("android.app.ActivityManager", "START_INTENT_NOT_RESOLVED", -91);
			}
			final Intent it = new Intent(intent);
			main.post(() -> launch(ai, it));
			return 0; /* START_SUCCESS */
		});
		Services.answer("android.app.IActivityClientController.finishActivity", (m, a) -> {
			IBinder token = arg(a, IBinder.class);
			main.post(() -> finish(token));
			return true;
		});
		Services.answer("android.app.IActivityClientController.onBackPressed", (m, a) -> {
			/* no task to move back: the activity finishes */
			Object cb = argOf(a, "android.app.Activity$RequestFinishCallback");
			if (cb == null && a != null && a.length > 1)
				cb = a[1];
			if (cb != null)
				call(cb, "requestFinish");
			return null;
		});
		Services.answer("android.app.IActivityClientController.willActivityBeVisible", (m, a) -> true);

		/* content providers of other packages: a settings provider with no
		 * settings, providers whose queries find nothing */
		Services.answer("android.app.IActivityManager.getContentProvider", (m, a) -> {
			String auth = null;
			for (Object o : a)
				if (o instanceof String)
					auth = (String) o; /* the last string: the authority */
			/* the media store: XenevaOS's folders (Storage) */
			if (Storage.AUTHORITY.equals(auth)) {
				Object app = get(thread, "mInitialApplication");
				return Storage.holder(app != null ? (Context) app : (Context) call(thread, "getSystemContext"));
			}
			ProviderInfo pi = new ProviderInfo();
			pi.authority = auth;
			pi.packageName = "android";
			pi.name = "StandIn";
			pi.applicationInfo = new ApplicationInfo();
			pi.applicationInfo.packageName = "android";
			Object holder = Class.forName("android.app.ContentProviderHolder")
				.getConstructor(ProviderInfo.class)
				.newInstance(pi);
			Object provider = new Services.StandIn("provider:" + auth).queryLocalInterface("android.content.IContentProvider");
			set(holder, "provider", provider);
			set(holder, "noReleaseNeeded", true);
			return holder;
		});
		Services.answer("android.content.IContentProvider.call", (m, a) -> new Bundle());
		/* storage: one volume, XenevaOS's file system (Storage) */
		Services.answer("android.os.storage.IStorageManager.getVolumeList", (m, a) -> Storage.volumes());
		/* audio: the focus is always this app's (XenevaOS mixes nothing away) */
		Services.answer("android.media.IAudioService.requestAudioFocus", (m, a) -> 1); /* AUDIOFOCUS_REQUEST_GRANTED */
		Services.answer("android.media.IAudioService.abandonAudioFocus", (m, a) -> 1);
		/* the input method's request tracker (Android 15 logs every show and
		 * hide of the keyboard under a token it asks for first) */
		Services.answer("com.android.internal.inputmethod.IImeTracker.onStart", (m, a) -> {
			java.lang.reflect.Constructor<?> k = Class.forName("android.view.inputmethod.ImeTracker$Token")
				.getDeclaredConstructor(IBinder.class, String.class);
			k.setAccessible(true);
			return k.newInstance(new Binder(), a != null && a.length > 0 && a[0] instanceof String ? a[0] : "apphost");
		});
		/* the input manager: one keyboard, the virtual one (an empty key
		 * character map: typed characters arrive as ACTION_MULTIPLE events
		 * carrying the text, see typed()) */
		Services.answer("android.hardware.input.IInputManager.getInputDevice", (m, a) -> keyboard((Integer) a[0]));
		Services.answer("android.hardware.input.IInputManager.getInputDeviceIds", (m, a) -> new int[] {-1});
		/* queries find nothing: an empty cursor of the columns asked for
		 * (framework helpers such as RingtoneManager do not expect null) */
		Services.answer("android.content.IContentProvider.query", (m, a) -> {
			String[] columns = arg(a, String[].class);
			return new android.database.MatrixCursor(columns != null ? columns : new String[] {"_id"});
		});
	}

	static Object keyboard(int id) throws Throwable {
		Object kcm = callStatic(Class.forName("android.view.KeyCharacterMap"), "obtainEmptyMap", id);
		Object b = make("android.view.InputDevice$Builder");
		call(b, "setId", id);
		call(b, "setName", "XenevaOS keyboard");
		call(b, "setSources", InputDevice.SOURCE_KEYBOARD);
		call(b, "setKeyboardType", InputDevice.KEYBOARD_TYPE_ALPHABETIC);
		call(b, "setKeyCharacterMap", kcm);
		return call(b, "build");
	}

	/* --view: an ACTION_VIEW intent for a URI, or for a XenevaOS file (by
	 * its media store URI when the store has it); a folder stands for its
	 * first audio file */
	static Intent viewIntent(String what) {
		Uri uri;
		String type = null;
		if (what.indexOf(':') > 0 && !what.startsWith("/"))
			uri = Uri.parse(what);
		else {
			String path = what;
			if (new File(path).isDirectory()) {
				Storage.Item first = Storage.firstAudioIn(path);
				if (first == null)
					say("no audio in " + path);
				else
					path = (String) first.cols.get("_data");
			}
			Uri media = Storage.uriOf(path);
			uri = media != null ? media : Uri.fromFile(new File(path));
			type = Storage.mimeOf(path);
		}
		Intent it = new Intent(Intent.ACTION_VIEW);
		if (type != null)
			it.setDataAndType(uri, type);
		else
			it.setData(uri);
		say("view " + uri);
		return it;
	}

	static ActivityInfo resolve(Intent intent) {
		if (intent == null || pkg.activities == null)
			return null;
		ComponentName cn = intent.getComponent();
		if (cn != null) {
			if (!cn.getPackageName().equals(pkg.packageName))
				return null;
			return find(cn.getClassName());
		}
		return null;
	}

	static ActivityInfo find(String name) {
		if (pkg.activities == null)
			return null;
		String full = name.startsWith(".") ? pkg.packageName + name : name;
		for (ActivityInfo ai : pkg.activities)
			if (ai.name.equals(full) || ai.name.endsWith("." + name))
				return ai;
		return null;
	}

	/* ---- SurfaceFlinger's name ----
	 * Every ViewRootImpl opens a SurfaceSession, and every Choreographer a
	 * display event receiver; both wait (forever) for the
	 * "SurfaceFlingerAIDL" service. This registers a binder under that name
	 * answering every call with an OK status and another such binder: the
	 * session's connection, the receiver's event connection. No surface is
	 * ever asked of it (the windows are drawn here).
	 *
	 * An event connection (IDisplayEventConnection) gives the receiver one
	 * end of a socket pair (its BitTube) and writes a vsync event into the
	 * other ~16 ms after each requestNextVsync: Choreographer's frames. */
	static final String EVENT_CONNECTION = "android.gui.IDisplayEventConnection";
	static final int EVENT_SIZE = 216; /* sizeof(DisplayEventReceiver::Event) in libgui */
	static final long FRAME_NS = 16_666_667L;
	static long vsyncId;

	static final class Composer extends Binder {
		java.io.FileDescriptor send;
		boolean pending, continuous;
		long lastVsync, count;

		@Override
		protected boolean onTransact(int code, android.os.Parcel data, android.os.Parcel reply, int flags) {
			if (code < FIRST_CALL_TRANSACTION || code > LAST_CALL_TRANSACTION) {
				try {
					return super.onTransact(code, data, reply, flags);
				} catch (Throwable e) {
					return false;
				}
			}
			boolean events = false;
			int start = data.dataPosition();
			try {
				data.enforceInterface(EVENT_CONNECTION);
				events = true;
			} catch (Throwable e) {
				data.setDataPosition(start);
			}
			if (events)
				return eventCall(code, data, reply);
			if (reply != null) {
				reply.writeInt(0); /* binder::Status OK */
				reply.writeStrongBinder(new Composer());
			}
			return true;
		}

		boolean eventCall(int code, android.os.Parcel data, android.os.Parcel reply) {
			try {
				switch (code) {
				case FIRST_CALL_TRANSACTION: { /* stealReceiveChannel(out BitTube) */
					java.io.FileDescriptor a = new java.io.FileDescriptor(), b = new java.io.FileDescriptor();
					android.system.Os.socketpair(android.system.OsConstants.AF_UNIX,
												 android.system.OsConstants.SOCK_SEQPACKET, 0, a, b);
					send = a;
					reply.writeInt(0);
					reply.writeInt(1); /* the parcelable is there */
					/* a BitTube parcel: the receive end, then the send end */
					reply.writeFileDescriptor(b);
					reply.writeFileDescriptor(a);
					int bfd = fdOf(b);
					android.system.Os.close(b); /* the parcel holds its own copies */
					say("display events: vsync source ready (socket pair " + fdOf(a) + ", " + bfd + ")");
					return true;
				}
				case FIRST_CALL_TRANSACTION + 1: /* setVsyncRate(int) */
					continuous = data.readInt() > 0;
					if (reply != null)
						reply.writeInt(0);
					if (continuous)
						schedule();
					return true;
				case FIRST_CALL_TRANSACTION + 2: /* oneway requestNextVsync() */
					schedule();
					return true;
				default: /* getLatestVsyncEventData: none (Choreographer copes) */
					return false;
				}
			} catch (Throwable e) {
				trace("display event call " + code, e);
				return false;
			}
		}

		void schedule() {
			if (pending || send == null)
				return;
			pending = true;
			long now = System.nanoTime();
			long due = lastVsync + FRAME_NS;
			long delayMs = due > now ? (due - now) / 1_000_000 : 0;
			main.postDelayed(this::vsync, delayMs);
		}

		void vsync() {
			pending = false;
			long ts = System.nanoTime();
			lastVsync = ts;
			java.nio.ByteBuffer ev = java.nio.ByteBuffer.allocate(EVENT_SIZE).order(java.nio.ByteOrder.LITTLE_ENDIAN);
			ev.putInt(0, ('v' << 24) | ('s' << 16) | ('y' << 8) | 'n'); /* DISPLAY_EVENT_VSYNC */
			ev.putLong(8, 0);										 /* display id */
			ev.putLong(16, ts);
			ev.putInt(24, (int) ++count);
			ev.putLong(32, FRAME_NS); /* VsyncEventData: frameInterval */
			ev.putInt(40, 0);		  /* preferredFrameTimelineIndex */
			ev.putInt(44, 7);		  /* frameTimelinesLength */
			for (int i = 0; i < 7; i++) {
				int at = 48 + 24 * i;
				ev.putLong(at, ++vsyncId);
				ev.putLong(at + 8, ts + FRAME_NS * (i + 1));  /* deadline */
				ev.putLong(at + 16, ts + FRAME_NS * (i + 2)); /* expected presentation */
			}
			try {
				android.system.Os.write(send, ev.array(), 0, EVENT_SIZE);
			} catch (Throwable e) {
				trace("vsync", e);
				send = null;
				return;
			}
			if (continuous)
				schedule();
		}
	}

	static int fdOf(java.io.FileDescriptor f) {
		try {
			return field(java.io.FileDescriptor.class, "descriptor").getInt(f);
		} catch (Throwable e) {
			return -1;
		}
	}

	static void surfaceFlinger() {
		try {
			Class<?> sm = Class.forName("android.os.ServiceManager");
			method(sm, "addService", 2).invoke(null, "SurfaceFlingerAIDL", new Composer());
			say("SurfaceFlingerAIDL registered (in process)");
		} catch (Throwable e) {
			trace("registering SurfaceFlingerAIDL", e);
		}
	}

	/* ---- audioserver's names ----
	 * AudioSystem's native side (AudioManager's focus requests, audio
	 * attributes, volume groups, output properties) waits for
	 * "media.audio_policy" and "media.audio_flinger" until they are
	 * published. Sound is played by XenevaOS here (libmedia_jni), so both
	 * names get a binder that answers every call "OK" with a zero result:
	 * no strategies, no volume groups, no devices, zero properties. The
	 * framework falls back to its legacy defaults for each. */
	static final class AudioServer extends Binder {
		@Override
		protected boolean onTransact(int code, android.os.Parcel data, android.os.Parcel reply, int flags) {
			if (code < FIRST_CALL_TRANSACTION || code > LAST_CALL_TRANSACTION) {
				try {
					return super.onTransact(code, data, reply, flags);
				} catch (Throwable e) {
					return false;
				}
			}
			if (reply != null)
				for (int i = 0; i < 8; i++)
					reply.writeInt(0); /* binder::Status OK, then zero / empty / false */
			return true;
		}
	}

	static void audioServer() {
		try {
			Class<?> sm = Class.forName("android.os.ServiceManager");
			for (String name : new String[] {"media.audio_policy", "media.audio_flinger"})
				method(sm, "addService", 2).invoke(null, name, new AudioServer());
		} catch (Throwable e) {
			trace("registering audioserver's names", e);
		}
	}

	/* ---- compatibility changes ----
	 * Behaviour changes gated on an app's target SDK: system_server gives
	 * every app process the ones disabled for it (otherwise an app targeting
	 * SDK 30 gets SDK 35's rules, e.g. PendingIntent mutability). The
	 * platform's change list: compatconfig/*.xml of /system/etc and the
	 * APEXes. A change is disabled when marked so, or when the target SDK is
	 * below its enableSinceTargetSdk / not above its enableAfterTargetSdk. */
	static long[] disabledChanges(int target) {
		java.util.TreeSet<Long> off = new java.util.TreeSet<>();
		ArrayList<File> dirs = new ArrayList<>();
		dirs.add(new File("/system/etc/compatconfig"));
		File[] apexes = new File("/apex").listFiles();
		if (apexes != null)
			for (File a : apexes)
				dirs.add(new File(a, "etc/compatconfig"));
		java.util.regex.Pattern change = java.util.regex.Pattern.compile("<compat-change([^>]*)>");
		java.util.regex.Pattern attr = java.util.regex.Pattern.compile("(\\w+)=\"([^\"]*)\"");
		int files = 0;
		for (File d : dirs) {
			File[] xs = d.listFiles();
			if (xs == null)
				continue;
			for (File x : xs) {
				/* long names list as 8.3 ones (FRAMEW~1.XML) on FAT */
				if (!x.getName().toLowerCase().endsWith(".xml"))
					continue;
				files++;
				try {
					String text = new String(java.nio.file.Files.readAllBytes(x.toPath()),
											 java.nio.charset.StandardCharsets.UTF_8);
					java.util.regex.Matcher m = change.matcher(text);
					while (m.find()) {
						java.util.regex.Matcher a = attr.matcher(m.group(1));
						long id = -1;
						boolean disabled = false;
						int since = 0, after = -1;
						while (a.find()) {
							String k = a.group(1), v = a.group(2);
							if (k.equals("id"))
								id = Long.parseLong(v);
							else if (k.equals("disabled"))
								disabled = v.equals("true");
							else if (k.equals("enableSinceTargetSdk"))
								since = Integer.parseInt(v);
							else if (k.equals("enableAfterTargetSdk"))
								after = Integer.parseInt(v);
						}
						if (id < 0)
							continue;
						if (disabled || (since > 0 && target < since) || (after >= 0 && target <= after))
							off.add(id);
					}
				} catch (Throwable e) {
					say("compatconfig " + x + ": " + e);
				}
			}
		}
		long[] r = new long[off.size()];
		int i = 0;
		for (long id : off)
			r[i++] = id;
		say("compatibility: " + r.length + " changes off for target SDK " + target + " (" + files + " files)");
		return r;
	}

	/* ---- the application ---- */

	static void bind(String apk) throws Throwable {
		Class<?> at = Class.forName("android.app.ActivityThread");
		try {
			callStatic(at, "initializeMainlineModules");
		} catch (Throwable e) {
			say("mainline modules: " + e);
		}
		thread = make("android.app.ActivityThread");
		set(thread, "mCoreSettings", new Bundle());
		call(thread, "attach", false, 0L);

		Context system = (Context) call(thread, "getSystemContext");
		int flags = PackageManager.GET_ACTIVITIES | PackageManager.GET_RECEIVERS | PackageManager.GET_SERVICES
			| PackageManager.GET_PROVIDERS | PackageManager.GET_META_DATA;
		pkg = system.getPackageManager().getPackageArchiveInfo(apk, flags);
		if (pkg == null)
			throw new IllegalArgumentException(apk + ": not an application package");
		ApplicationInfo ai = pkg.applicationInfo;
		ai.sourceDir = ai.publicSourceDir = apk;
		String data = "/data/data/" + pkg.packageName;
		new File(data).mkdirs();
		ai.dataDir = data;
		set(ai, "credentialProtectedDataDir", data);
		set(ai, "deviceProtectedDataDir", data);
		ai.nativeLibraryDir = new File(new File(apk).getParentFile(), "lib/arm64").getPath();
		/* the ABI the package manager would have chosen: LoadedApk then adds
		 * APK!/lib/arm64-v8a to the library path, where an APK that keeps its
		 * native libraries uncompressed (extractNativeLibs="false", the
		 * default since Android 6) has them; the linker maps them from there */
		set(ai, "primaryCpuAbi", "arm64-v8a");
		ai.uid = Process.myUid();
		ai.flags |= ApplicationInfo.FLAG_INSTALLED | ApplicationInfo.FLAG_HAS_CODE;
		ai.enabled = true;
		for (ComponentInfo[] cs : new ComponentInfo[][] {pkg.activities, pkg.services, pkg.providers, pkg.receivers})
			if (cs != null)
				for (ComponentInfo c : cs)
					c.applicationInfo = ai;
		Services.app = pkg;
		CharSequence l = ai.nonLocalizedLabel;
		label = l != null ? l.toString() : pkg.packageName;
		say("package " + pkg.packageName + " " + pkg.versionName + ", target SDK " + ai.targetSdkVersion + ", "
			+ (pkg.activities == null ? 0 : pkg.activities.length) + " activities, "
			+ (pkg.providers == null ? 0 : pkg.providers.length) + " providers");

		Object bindData = make("android.app.ActivityThread$AppBindData");
		set(bindData, "processName", pkg.packageName);
		set(bindData, "appInfo", ai);
		set(bindData, "providers", pkg.providers == null ? new ArrayList<ProviderInfo>()
								   : new ArrayList<>(Arrays.asList(pkg.providers)));
		set(bindData, "config", new Configuration(config));
		set(bindData, "compatInfo", Class.forName("android.content.res.CompatibilityInfo")
			.getField("DEFAULT_COMPATIBILITY_INFO")
			.get(null));
		set(bindData, "disabledCompatChanges", disabledChanges(ai.targetSdkVersion));
		set(bindData, "mLoggableCompatChanges", new long[0]);
		set(bindData, "buildSerial", "unknown");
		set(bindData, "startRequestedElapsedTime", SystemClock.elapsedRealtime());
		set(bindData, "startRequestedUptime", SystemClock.uptimeMillis());
		call(thread, "handleBindApplication", bindData);
		Object app = get(thread, "mInitialApplication");
		say("application " + (app == null ? "none" : app.getClass().getName()) + " created" + since());
		try {
			ApplicationInfo cur = (ApplicationInfo) call(app, "getApplicationInfo");
			if (cur != null && cur.loadLabel(((Context) app).getPackageManager()) != null)
				label = cur.loadLabel(((Context) app).getPackageManager()).toString();
		} catch (Throwable e) {
		}
	}

	/* ---- activities ---- */

	static Rec top() {
		return stack.isEmpty() ? null : stack.get(stack.size() - 1);
	}

	static Rec rec(IBinder token) {
		for (Rec r : stack)
			if (r.token == token)
				return r;
		return null;
	}

	/* what the activity manager's launch, start and resume transactions do */
	static void launch(ActivityInfo ai, Intent intent) {
		Rec below = top();
		try {
			Object pending = make("android.app.servertransaction.PendingTransactionActions");
			if (below != null)
				call(thread, "handlePauseActivity", below.r, false, true, false, pending, "AppHost launch");

			if (intent == null) {
				intent = new Intent(Intent.ACTION_MAIN);
				intent.addCategory(Intent.CATEGORY_LAUNCHER);
			}
			intent.setComponent(new ComponentName(pkg.packageName, ai.name));
			Rec rec = new Rec();
			rec.token = new Binder();
			rec.name = ai.name;
			rec.r = make("android.app.ActivityThread$ActivityClientRecord");
			set(rec.r, "token", rec.token);
			set(rec.r, "intent", intent);
			set(rec.r, "activityInfo", ai);
			set(rec.r, "ident", ++ident);
			set(rec.r, "compatInfo", Class.forName("android.content.res.CompatibilityInfo")
				.getField("DEFAULT_COMPATIBILITY_INFO")
				.get(null));
			say("launching " + ai.name);
			rec.activity = (Activity) call(thread, "handleLaunchActivity", rec.r, pending, 0, null);
			if (rec.activity == null) {
				say(ai.name + " did not start");
				if (below != null)
					resume(below);
				return;
			}
			stack.add(rec);
			call(thread, "handleStartActivity", rec.r, pending, null);

			/* a window without a hardware renderer or an input channel:
			 * its frames are drawn here, its input comes from here */
			WindowManager.LayoutParams lp = rec.activity.getWindow().getAttributes();
			lp.flags &= ~constant("android.view.WindowManager$LayoutParams", "FLAG_HARDWARE_ACCELERATED", 0x01000000);
			int noChannel = constant("android.view.WindowManager$LayoutParams", "INPUT_FEATURE_NO_INPUT_CHANNEL", 2);
			Field inputFeatures = field(WindowManager.LayoutParams.class, "inputFeatures");
			inputFeatures.setInt(lp, inputFeatures.getInt(lp) | noChannel);

			call(thread, "handleResumeActivity", rec.r, true, true, false, "AppHost launch");
			focus(rec);
			say(ai.name + " resumed" + (rec.activity.isFinishing() ? " (finishing)" : "") + since());
			if (below != null) {
				try {
					call(thread, "handleStopActivity", below.r, pending, false, "AppHost launch");
				} catch (Throwable e) {
					trace("stopping " + below.name, e);
				}
			}
		} catch (Throwable e) {
			trace("launching " + ai.name, e);
			if (below != null && top() == below)
				resume(below);
		}
		redraw = true;
	}

	static void resume(Rec rec) {
		try {
			call(thread, "performRestartActivity", rec.r, true);
			call(thread, "handleResumeActivity", rec.r, true, false, false, "AppHost back");
			focus(rec);
		} catch (Throwable e) {
			trace("resuming " + rec.name, e);
		}
		redraw = true;
	}

	static void focus(Rec rec) {
		try {
			Object root = viewRoot(rec);
			if (root != null)
				call(root, "windowFocusChanged", true);
		} catch (Throwable e) {
			trace("focus", e);
		}
	}

	static void finish(IBinder token) {
		Rec rec = rec(token);
		if (rec == null)
			return;
		boolean wasTop = rec == top();
		say("finishing " + rec.name);
		try {
			Object pending = make("android.app.servertransaction.PendingTransactionActions");
			if (wasTop)
				call(thread, "handlePauseActivity", rec.r, true, false, false, pending, "AppHost finish");
			call(thread, "handleDestroyActivity", rec.r, true, false, "AppHost finish");
		} catch (Throwable e) {
			trace("finishing " + rec.name, e);
		}
		stack.remove(rec);
		if (stack.isEmpty()) {
			say("no activity left");
			quit();
			return;
		}
		if (wasTop)
			resume(top());
	}

	static void quit() {
		if (win != null)
			win.close();
		say("done");
		System.exit(0);
	}

	static Object viewRoot(Rec rec) throws Throwable {
		if (rec == null || rec.activity == null || rec.activity.getWindow() == null)
			return null;
		View decor = rec.activity.getWindow().peekDecorView();
		return decor == null ? null : call(decor, "getViewRootImpl");
	}

	/* ---- windows: the window manager's part ---- */

	static final java.util.Map<IBinder, Rect> frames = new java.util.HashMap<>();
	static final ArrayList<Object> channels = new ArrayList<>(); /* both ends, kept open */

	/* where a window goes: an application's own (full) window fills the
	 * display; others (dialogs, popups, menus) take their measured size,
	 * placed by their gravity and x, y -- as Android's window manager does */
	static Rect frameFor(WindowManager.LayoutParams lp, int rw, int rh) {
		int w = lp.width == WindowManager.LayoutParams.MATCH_PARENT || rw <= 0 ? W : Math.min(rw, W);
		int h = lp.height == WindowManager.LayoutParams.MATCH_PARENT || rh <= 0 ? H : Math.min(rh, H);
		if (w >= W && h >= H)
			return new Rect(0, 0, W, H);
		int g = lp.gravity != 0 ? lp.gravity : (android.view.Gravity.TOP | android.view.Gravity.START);
		Rect out = new Rect();
		android.view.Gravity.apply(g, w, h, new Rect(0, 0, W, H), lp.x, lp.y, out, View.LAYOUT_DIRECTION_LTR);
		/* on the display */
		if (out.right > W)
			out.offset(W - out.right, 0);
		if (out.bottom > H)
			out.offset(0, H - out.bottom);
		if (out.left < 0)
			out.offset(-out.left, 0);
		if (out.top < 0)
			out.offset(0, -out.top);
		return out;
	}

	/* a window to draw and send input to */
	static final class Win {
		Object root; /* ViewRootImpl */
		View view;
		WindowManager.LayoutParams lp;
		Rect frame;
	}

	/* the windows, bottom first (the order WindowManagerGlobal added them) */
	static ArrayList<Win> windows() throws Throwable {
		ArrayList<Win> out = new ArrayList<>();
		Object wmg = callStatic(Class.forName("android.view.WindowManagerGlobal"), "getInstance");
		@SuppressWarnings("unchecked")
		ArrayList<Object> roots = new ArrayList<>((java.util.List<Object>) get(wmg, "mRoots"));
		for (Object root : roots) {
			View v = (View) call(root, "getView");
			if (v == null || v.getVisibility() != View.VISIBLE)
				continue;
			Win w = new Win();
			w.root = root;
			w.view = v;
			w.lp = (WindowManager.LayoutParams) get(root, "mWindowAttributes");
			Rect f = frames.get((IBinder) get(root, "mWindow"));
			w.frame = f != null ? f : new Rect(0, 0, W, H);
			out.add(w);
		}
		return out;
	}

	static Object focused;

	/* the topmost window that takes focus has it (keys go there) */
	static void updateFocus(ArrayList<Win> ws) throws Throwable {
		Object want = null;
		for (int i = ws.size() - 1; i >= 0 && want == null; i--)
			if ((ws.get(i).lp.flags & WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE) == 0)
				want = ws.get(i).root;
		if (want == focused)
			return;
		if (focused != null) {
			try {
				call(focused, "windowFocusChanged", false);
			} catch (Throwable e) {
				/* gone already */
			}
		}
		focused = want;
		if (want != null)
			call(want, "windowFocusChanged", true);
	}

	/* ---- frames ---- */

	static void frame() throws Throwable {
		ticks++;
		if (win != null)
			events();
		Rec rec = top();
		if (rec == null)
			return;
		View decor = rec.activity.getWindow().peekDecorView();
		ArrayList<Win> ws = windows();
		updateFocus(ws);
		boolean dirty = redraw;
		for (Win w : ws) {
			Rect d = (Rect) get(w.root, "mDirty");
			Field full = field(w.root.getClass(), "mFullRedrawNeeded");
			if (!d.isEmpty() || full.getBoolean(w.root))
				dirty = true;
			d.setEmpty();
			full.setBoolean(w.root, false);
		}
		if (dirty)
			for (Win w : ws)
				field(get(w.root, "mAttachInfo").getClass(), "mDrawingTime").setLong(get(w.root, "mAttachInfo"),
																					   SystemClock.uptimeMillis());
		Object root = decor == null ? null : call(decor, "getViewRootImpl");
		if (decor != null && decor.getWidth() == 0 && ticks > 40 && ticks % 40 == 1) {
			/* the window was never laid out: lay it out here */
			say("laying the window out (" + (root == null ? "no view root" : "view root did not") + ")");
			decor.measure(View.MeasureSpec.makeMeasureSpec(W, View.MeasureSpec.EXACTLY),
						  View.MeasureSpec.makeMeasureSpec(H, View.MeasureSpec.EXACTLY));
			decor.layout(0, 0, W, H);
			dirty = true;
		}
		if (!dirty)
			return;
		redraw = false;
		canvas.drawColor(Color.WHITE);
		titleBar();
		for (Win w : ws) {
			if (w.view.getWidth() <= 0)
				continue;
			int save = canvas.save();
			canvas.translate(0, BAR);
			canvas.clipRect(0, 0, W, H);
			if ((w.lp.flags & WindowManager.LayoutParams.FLAG_DIM_BEHIND) != 0) {
				/* a dialog dims what is behind it */
				barPaint.setColor(Color.argb((int) (255 * w.lp.dimAmount), 0, 0, 0));
				canvas.drawRect(0, 0, W, H, barPaint);
			}
			canvas.translate(w.frame.left, w.frame.top);
			canvas.clipRect(0, 0, w.frame.width(), w.frame.height());
			w.view.draw(canvas);
			canvas.restoreToCount(save);
		}
		drawnFrames++;
		if (!shownLaidOut && decor != null && decor.getWidth() > 0) {
			shownLaidOut = true;
			say("app on screen: " + decor.getWidth() + "x" + decor.getHeight() + since());
		}
		if (drawnFrames == 1)
			say("first frame: window " + (decor == null ? "none" : decor.getWidth() + "x" + decor.getHeight()) + since());
		if (win != null) {
			bitmap.getPixels(pixels, 0, W, 0, 0, W, H + BAR);
			win.blit(pixels, 0, 0, W, H + BAR, W);
			win.showAll();
		}
	}

	static final Paint barPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

	static void titleBar() {
		Paint p = barPaint;
		p.setColor(0xFF202124);
		canvas.drawRect(0, 0, W, BAR, p);
		p.setColor(0xFF3DDC84);
		canvas.drawRect(0, BAR - 2, W, BAR, p);
		p.setColor(Color.WHITE);
		p.setTextSize(15);
		/* back arrow, label, close cross */
		p.setStrokeWidth(2);
		canvas.drawLine(10, BAR / 2 - 1, 20, BAR / 2 - 7, p);
		canvas.drawLine(10, BAR / 2 - 1, 20, BAR / 2 + 5, p);
		Rec rec = top();
		String t = label + (rec != null && stack.size() > 1 ? "  ›  " + simple(rec.name) : "");
		canvas.drawText(t, 34, BAR / 2 + 4, p);
		canvas.drawLine(W - 20, BAR / 2 - 7, W - 8, BAR / 2 + 5, p);
		canvas.drawLine(W - 20, BAR / 2 + 5, W - 8, BAR / 2 - 7, p);
	}

	static String simple(String cls) {
		int dot = cls.lastIndexOf('.');
		return dot < 0 ? cls : cls.substring(dot + 1);
	}

	/* ---- input ---- */

	static int lastButtons;
	static boolean touching, dragging;
	static long downTime;
	static int dragX, dragY, winX, winY;
	static int meta;

	static void events() throws Throwable {
		for (Event e; (e = win.poll()) != null;) {
			switch (e.type) {
			case Event.CLOSED:
				quit();
				return;
			case Event.MOUSE:
				mouse(e.x, e.y, e.buttons);
				break;
			case Event.LEAVE:
				if (touching)
					touch(MotionEvent.ACTION_CANCEL, 0, 0);
				touching = dragging = false;
				lastButtons = 0;
				break;
			case Event.KEY:
				key(e.key);
				break;
			}
		}
	}

	static void mouse(int x, int y, int buttons) throws Throwable {
		boolean down = (buttons & 1) != 0, wasDown = (lastButtons & 1) != 0;
		lastButtons = buttons;
		if (dragging) {
			if (!down) {
				dragging = false;
				return;
			}
			/* x, y are window relative and the window moves with them */
			int sx = win.x() + x, sy = win.y() + y;
			win.moveTo(winX + sx - dragX, winY + sy - dragY);
			return;
		}
		if (down && !wasDown && y < BAR) {
			if (x < 30)
				back();
			else if (x > W - 30)
				quit();
			else {
				dragging = true;
				winX = win.x();
				winY = win.y();
				dragX = winX + x;
				dragY = winY + y;
			}
			return;
		}
		float cx = x, cy = Math.max(0, y - BAR);
		if (down && !wasDown) {
			downTime = SystemClock.uptimeMillis();
			touching = true;
			touch(MotionEvent.ACTION_DOWN, cx, cy);
		} else if (down && touching)
			touch(MotionEvent.ACTION_MOVE, cx, cy);
		else if (!down && touching) {
			touching = false;
			touch(MotionEvent.ACTION_UP, cx, cy);
		}
	}

	static Win touchTarget;

	/* the window a gesture goes to, picked at its first touch: the topmost
	 * one under it; a touch-modal one (a dialog, a focused popup) takes
	 * touches outside it too (a popup closes on them); one watching outside
	 * touches hears ACTION_OUTSIDE and the touch goes on down */
	static Win pick(float x, float y) throws Throwable {
		ArrayList<Win> ws = windows();
		for (int i = ws.size() - 1; i >= 0; i--) {
			Win w = ws.get(i);
			int fl = w.lp.flags;
			if ((fl & WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE) != 0)
				continue;
			if (w.frame.contains((int) x, (int) y))
				return w;
			boolean modal = (fl & WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL) == 0
				&& (fl & WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE) == 0;
			if (modal)
				return w;
			if ((fl & WindowManager.LayoutParams.FLAG_WATCH_OUTSIDE_TOUCH) != 0)
				send(w, MotionEvent.ACTION_OUTSIDE, x, y);
		}
		return null;
	}

	static void touch(int action, float x, float y) throws Throwable {
		if (action == MotionEvent.ACTION_DOWN)
			touchTarget = pick(x, y);
		Win w = touchTarget;
		if (w == null)
			return;
		send(w, action, x, y);
		if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL)
			touchTarget = null;
	}

	static void send(Win w, int action, float sx, float sy) throws Throwable {
		Object root = w.root;
		float x = sx - w.frame.left, y = sy - w.frame.top;
		/* one finger of a modest contact size (obtain's default is 1.0: a
		 * finger the size of the screen, to apps sizing strokes by it) */
		MotionEvent.PointerProperties pp = new MotionEvent.PointerProperties();
		pp.id = 0;
		pp.toolType = MotionEvent.TOOL_TYPE_FINGER;
		MotionEvent.PointerCoords pc = new MotionEvent.PointerCoords();
		pc.x = x;
		pc.y = y;
		pc.pressure = 1f;
		pc.size = 0.05f;
		pc.touchMajor = pc.touchMinor = 8f * DPI / 160f;
		pc.toolMajor = pc.toolMinor = pc.touchMajor;
		MotionEvent ev = MotionEvent.obtain(downTime, SystemClock.uptimeMillis(), action, 1,
											new MotionEvent.PointerProperties[] {pp}, new MotionEvent.PointerCoords[] {pc},
											meta, 0, 1f, 1f, 0, 0, InputDevice.SOURCE_TOUCHSCREEN, 0);
		call(root, "dispatchInputEvent", ev);
	}

	static void back() throws Throwable {
		sendKey(KeyEvent.KEYCODE_BACK, true);
		sendKey(KeyEvent.KEYCODE_BACK, false);
	}

	static long keyDown;

	static void sendKey(int code, boolean down) throws Throwable {
		Object root = focused != null ? focused : viewRoot(top());
		if (root == null)
			return;
		long now = SystemClock.uptimeMillis();
		if (down)
			keyDown = now;
		KeyEvent ev = new KeyEvent(keyDown, now, down ? KeyEvent.ACTION_DOWN : KeyEvent.ACTION_UP, code, 0, meta,
								   KeyCharacterMapVirtual, 0, 0, InputDevice.SOURCE_KEYBOARD);
		call(root, "dispatchInputEvent", ev);
	}

	static final int KeyCharacterMapVirtual = -1; /* KeyCharacterMap.VIRTUAL_KEYBOARD */

	/* PS/2 set 1 scancodes (XenevaOS key events) to Android key codes */
	static final int[] SET1 = new int[0x60];
	static final int[] SET1_EXT = new int[0x80];
	static {
		int[] row = {KeyEvent.KEYCODE_BACK, KeyEvent.KEYCODE_1, KeyEvent.KEYCODE_2, KeyEvent.KEYCODE_3,
					 KeyEvent.KEYCODE_4, KeyEvent.KEYCODE_5, KeyEvent.KEYCODE_6, KeyEvent.KEYCODE_7,
					 KeyEvent.KEYCODE_8, KeyEvent.KEYCODE_9, KeyEvent.KEYCODE_0, KeyEvent.KEYCODE_MINUS,
					 KeyEvent.KEYCODE_EQUALS, KeyEvent.KEYCODE_DEL, KeyEvent.KEYCODE_TAB};
		for (int i = 0; i < row.length; i++)
			SET1[0x01 + i] = row[i];
		String q = "qwertyuiop", a = "asdfghjkl", z = "zxcvbnm";
		for (int i = 0; i < q.length(); i++)
			SET1[0x10 + i] = KeyEvent.KEYCODE_A + q.charAt(i) - 'a';
		for (int i = 0; i < a.length(); i++)
			SET1[0x1E + i] = KeyEvent.KEYCODE_A + a.charAt(i) - 'a';
		for (int i = 0; i < z.length(); i++)
			SET1[0x2C + i] = KeyEvent.KEYCODE_A + z.charAt(i) - 'a';
		SET1[0x1A] = KeyEvent.KEYCODE_LEFT_BRACKET;
		SET1[0x1B] = KeyEvent.KEYCODE_RIGHT_BRACKET;
		SET1[0x1C] = KeyEvent.KEYCODE_ENTER;
		SET1[0x1D] = KeyEvent.KEYCODE_CTRL_LEFT;
		SET1[0x27] = KeyEvent.KEYCODE_SEMICOLON;
		SET1[0x28] = KeyEvent.KEYCODE_APOSTROPHE;
		SET1[0x29] = KeyEvent.KEYCODE_GRAVE;
		SET1[0x2A] = KeyEvent.KEYCODE_SHIFT_LEFT;
		SET1[0x2B] = KeyEvent.KEYCODE_BACKSLASH;
		SET1[0x33] = KeyEvent.KEYCODE_COMMA;
		SET1[0x34] = KeyEvent.KEYCODE_PERIOD;
		SET1[0x35] = KeyEvent.KEYCODE_SLASH;
		SET1[0x36] = KeyEvent.KEYCODE_SHIFT_RIGHT;
		SET1[0x38] = KeyEvent.KEYCODE_ALT_LEFT;
		SET1[0x39] = KeyEvent.KEYCODE_SPACE;
		SET1[0x3A] = KeyEvent.KEYCODE_CAPS_LOCK;
		for (int i = 0; i < 10; i++)
			SET1[0x3B + i] = KeyEvent.KEYCODE_F1 + i;
		SET1_EXT[0x1C] = KeyEvent.KEYCODE_ENTER;
		SET1_EXT[0x1D] = KeyEvent.KEYCODE_CTRL_RIGHT;
		SET1_EXT[0x38] = KeyEvent.KEYCODE_ALT_RIGHT;
		SET1_EXT[0x47] = KeyEvent.KEYCODE_MOVE_HOME;
		SET1_EXT[0x48] = KeyEvent.KEYCODE_DPAD_UP;
		SET1_EXT[0x49] = KeyEvent.KEYCODE_PAGE_UP;
		SET1_EXT[0x4B] = KeyEvent.KEYCODE_DPAD_LEFT;
		SET1_EXT[0x4D] = KeyEvent.KEYCODE_DPAD_RIGHT;
		SET1_EXT[0x4F] = KeyEvent.KEYCODE_MOVE_END;
		SET1_EXT[0x50] = KeyEvent.KEYCODE_DPAD_DOWN;
		SET1_EXT[0x51] = KeyEvent.KEYCODE_PAGE_DOWN;
		SET1_EXT[0x53] = KeyEvent.KEYCODE_FORWARD_DEL;
	}

	/* the character a set 1 scancode types (US layout), 0: not a character */
	static final String PLAIN = "\0\0" + "1234567890-=" + "\0\0" + "qwertyuiop[]" + "\0\0" + "asdfghjkl;'`"
		+ "\0\\" + "zxcvbnm,./" + "\0\0\0 ";
	static final String SHIFTED = "\0\0" + "!@#$%^&*()_+" + "\0\0" + "QWERTYUIOP{}" + "\0\0" + "ASDFGHJKL:\"~"
		+ "\0|" + "ZXCVBNM<>?" + "\0\0\0 ";
	static boolean caps;

	static char typed(int index, boolean ext) {
		if (ext || index >= PLAIN.length() || (meta & (KeyEvent.META_CTRL_ON | KeyEvent.META_ALT_ON)) != 0)
			return 0;
		if (index == 0x3A) { /* caps lock */
			caps = !caps;
			return 0;
		}
		char c = PLAIN.charAt(index);
		if (c == 0)
			return 0;
		boolean shift = (meta & KeyEvent.META_SHIFT_ON) != 0;
		if (Character.isLetter(c))
			shift ^= caps;
		return shift ? SHIFTED.charAt(index) : c;
	}

	static void key(int scancode) throws Throwable {
		boolean released = (scancode & 0x80) != 0;
		int index = scancode & 0x7F;
		boolean ext = (scancode & 0xFF00) == 0xE000;
		int code = ext ? SET1_EXT[index] : (index < SET1.length ? SET1[index] : 0);
		if (code == 0)
			return;
		int bit = 0;
		switch (code) {
		case KeyEvent.KEYCODE_SHIFT_LEFT:
			bit = KeyEvent.META_SHIFT_ON | KeyEvent.META_SHIFT_LEFT_ON;
			break;
		case KeyEvent.KEYCODE_SHIFT_RIGHT:
			bit = KeyEvent.META_SHIFT_ON | KeyEvent.META_SHIFT_RIGHT_ON;
			break;
		case KeyEvent.KEYCODE_CTRL_LEFT:
		case KeyEvent.KEYCODE_CTRL_RIGHT:
			bit = KeyEvent.META_CTRL_ON;
			break;
		case KeyEvent.KEYCODE_ALT_LEFT:
		case KeyEvent.KEYCODE_ALT_RIGHT:
			bit = KeyEvent.META_ALT_ON;
			break;
		}
		if (bit != 0)
			meta = released ? meta & ~bit : meta | bit;
		char c = released ? 0 : typed(index, ext);
		if (c != 0) {
			/* text: the character itself (no key character map to look it up) */
			Object root = focused != null ? focused : viewRoot(top());
			if (root != null)
				call(root, "dispatchInputEvent",
					 new KeyEvent(SystemClock.uptimeMillis(), String.valueOf(c), KeyCharacterMapVirtual, 0));
			return;
		}
		sendKey(code, !released);
	}

	/* ---- headless: the last frame as a PNG on the console ---- */

	static void shot() {
		ByteArrayOutputStream png = new ByteArrayOutputStream();
		bitmap.compress(Bitmap.CompressFormat.PNG, 100, png);
		String b64 = Base64.getEncoder().encodeToString(png.toByteArray());
		say("shot " + W + "x" + (H + BAR) + ", " + png.size() + " bytes png");
		/* numbered lines: the reader knows what is missing */
		int n = 0;
		for (int i = 0; i < b64.length(); i += 96, n++)
			System.out.println("[shot] " + n + " " + b64.substring(i, Math.min(b64.length(), i + 96)));
		System.out.println("[shot] end " + n + " " + png.size());
	}

	/* a main thread stuck in one call (a binder call nobody answers, a
	 * service that never comes): where it is, every 20 s */
	static volatile long busySince, lastTick;
	static volatile String busyWith;

	static void busy(String what) {
		busyWith = what;
		busySince = what == null ? 0 : SystemClock.uptimeMillis();
	}

	static void watchdog(final Thread mainThread) {
		Thread w = new Thread(() -> {
			long reported = 0;
			while (true) {
				try {
					Thread.sleep(5000);
				} catch (InterruptedException e) {
					return;
				}
				long since = busySince;
				String with = busyWith;
				if (since == 0) {
					/* between our own calls: the frame ticks have to keep coming */
					since = lastTick;
					with = "the looper (last frame tick " + ticks + ")";
				}
				if (since == 0 || since == reported || SystemClock.uptimeMillis() - since < 20000)
					continue;
				busyWith = with;
				reported = since;
				say("main thread stuck " + (SystemClock.uptimeMillis() - since) / 1000 + " s in " + busyWith + ":");
				for (StackTraceElement e : mainThread.getStackTrace())
					say("    at " + e);
			}
		}, "AppHost watchdog");
		w.setDaemon(true);
		w.start();
	}

	/* a spiral drawn with the finger, then a straight line: from tick 15 */
	static void stroke() throws Throwable {
		long t = ticks - 15;
		if (t < 0 || t > 40 || top() == null)
			return;
		float cx = W / 2f, cy = H / 2f;
		if (t == 0) {
			downTime = SystemClock.uptimeMillis();
			touch(MotionEvent.ACTION_DOWN, cx, cy);
		} else if (t < 30) {
			double a = t * 0.5;
			float r = 6f * t;
			touch(MotionEvent.ACTION_MOVE, cx + (float) (Math.cos(a) * r), cy + (float) (Math.sin(a) * r));
		} else if (t == 30) {
			touch(MotionEvent.ACTION_UP, cx, cy);
		} else if (t == 32) {
			downTime = SystemClock.uptimeMillis();
			touch(MotionEvent.ACTION_DOWN, 40, H - 80);
		} else if (t < 40) {
			touch(MotionEvent.ACTION_MOVE, 40 + (t - 32) * 50, H - 80);
		} else {
			touch(MotionEvent.ACTION_UP, W - 40, H - 80);
			say("scripted strokes sent");
		}
	}

	/* the --tap points, one every 60 ticks from tick 60: down, then up */
	static void tap() throws Throwable {
		long t = ticks - 60;
		if (t < 0 || top() == null)
			return;
		int n = (int) (t / 60), phase = (int) (t % 60);
		if (n >= taps.size())
			return;
		float[] p = taps.get(n);
		if (phase == 0) {
			downTime = SystemClock.uptimeMillis();
			touch(MotionEvent.ACTION_DOWN, p[0], p[1]);
		} else if (phase == 3) {
			touch(MotionEvent.ACTION_UP, p[0], p[1]);
			say("tap " + (int) p[0] + "," + (int) p[1]);
		}
	}

	static final Runnable tick = new Runnable() {
		@Override
		public void run() {
			try {
				busy("frame " + ticks);
				if (strokes)
					stroke();
				if (!taps.isEmpty())
					tap();
				frame();
				busy(null);
				lastTick = SystemClock.uptimeMillis();
			} catch (Throwable t) {
				trace("frame", t);
			}
			if (headless && ticks >= maxTicks) {
				redraw = true;
				try {
					frame();
				} catch (Throwable t) {
				}
				shot();
				quit();
				return;
			}
			main.postDelayed(this, 30);
		}
	};

	public static void main(String[] args) throws Throwable {
		String apk = null, activity = null;
		for (int i = 0; i < args.length; i++) {
			String a = args[i];
			if (a.equals("--size") && i + 1 < args.length) {
				String[] wh = args[++i].split("x");
				W = Integer.parseInt(wh[0]);
				H = Integer.parseInt(wh[1]);
			} else if (a.equals("--dpi") && i + 1 < args.length)
				DPI = Integer.parseInt(args[++i]);
			else if (a.equals("--ticks") && i + 1 < args.length)
				maxTicks = Long.parseLong(args[++i]);
			else if (a.equals("--headless"))
				headless = true;
			else if (a.equals("--strokes"))
				strokes = true;
			else if (a.equals("--view") && i + 1 < args.length)
				view = args[++i];
			else if (a.equals("--tap") && i + 1 < args.length) {
				String[] xy = args[++i].split(",");
				taps.add(new float[] {Float.parseFloat(xy[0]), Float.parseFloat(xy[1])});
			}
			else if (apk == null)
				apk = a;
			else if (activity == null)
				activity = a;
		}
		if (apk == null) {
			say("usage: AppHost APK [ACTIVITY] [--size WxH] [--dpi N] [--headless] [--ticks N]");
			return;
		}
		if (headless && maxTicks < 0)
			maxTicks = 150;

		/* the window library now, in the host's own linker namespace: once
		 * an application is bound, the class path's native libraries go to
		 * an isolated namespace (and a second libc) */
		if (!headless)
			System.loadLibrary("xecanvas");
		/* an exception a background thread does not catch: reported, and
		 * that thread ends -- Android would kill the whole app (the main
		 * thread's are caught in the loop below) */
		Thread.setDefaultUncaughtExceptionHandler((t, e) -> trace("uncaught in thread " + t.getName(), e));
		Looper.prepareMainLooper();
		/* asynchronous: past ViewRootImpl's sync barriers, as SurfaceFlinger's
		 * vsync and the input dispatcher's events are */
		main = Handler.createAsync(Looper.myLooper());
		try {
			/* software rendering: no RenderThread, no EGL */
			Class.forName("android.view.ThreadedRenderer").getField("sRendererEnabled").setBoolean(null, false);
		} catch (Throwable e) {
			say("hardware renderer stays: " + e);
		}
		watchdog(Thread.currentThread());
		config = makeConfig();
		displayInfo = makeDisplayInfo();
		Services.install(null);
		answers();
		surfaceFlinger();
		audioServer();

		try {
			busy("bind");
			bind(apk);
			busy(null);
		} catch (Throwable e) {
			trace("binding " + apk, e);
			return;
		}

		ActivityInfo ai = activity != null ? find(activity) : null;
		if (ai == null && activity != null) {
			say("no activity " + activity + " in " + pkg.packageName);
			return;
		}
		if (ai == null && pkg.activities != null && pkg.activities.length > 0)
			ai = pkg.activities[0];
		if (ai == null) {
			say(pkg.packageName + " has no activity");
			return;
		}

		bitmap = Bitmap.createBitmap(W, H + BAR, Bitmap.Config.ARGB_8888);
		canvas = new Canvas(bitmap);
		pixels = new int[W * (H + BAR)];
		if (!headless) {
			win = Window.open(label, 300, 20, W, H + BAR);
			if (win == null)
				say("no desktop window: drawing off screen");
			else
				say("window " + W + "x" + (H + BAR));
		}

		final ActivityInfo first = ai;
		final String data = view;
		main.post(() -> {
			busy("launch " + first.name);
			launch(first, data != null ? viewIntent(data) : null);
			busy(null);
		});
		main.post(tick);
		/* an exception out of a message (a frame callback, a traversal)
		 * is reported, and the loop goes on */
		while (true) {
			try {
				Looper.loop();
				return;
			} catch (Throwable t) {
				trace("main loop", t);
			}
		}
	}
}
