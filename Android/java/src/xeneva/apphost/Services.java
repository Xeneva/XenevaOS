/*
 * xeneva.apphost.Services -- system services for an APK run without
 * system_server: stand-ins inside the app's own process.
 *
 * The framework reaches a service as
 *   IXxx.Stub.asInterface(ServiceManager.getService("xxx"))
 * and asInterface first asks the binder for a local object. So
 * ServiceManager's cache gets one stand-in binder per service whose local
 * object is a java.lang.reflect.Proxy of the service's interface: every
 * call answers with a neutral default (false, 0, null, an empty list or
 * array) unless an answer is given here (no navigation bar, every
 * permission granted, PackageManager knowing the APK being run).
 */

package xeneva.apphost;

import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.os.Binder;
import android.os.IBinder;
import android.os.IInterface;
import android.util.Log;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

public final class Services {
	static final String TAG = "AppHost";

	/** what PackageManager answers about the APK being run */
	static PackageInfo app;

	/** a call's answer: a value, or DEFAULT for the neutral one */
	interface Answer {
		Object answer(Method m, Object[] args) throws Throwable;
	}

	static final Object DEFAULT = new Object();
	static final Map<String, Answer> answers = new HashMap<>();

	static Object neutral(Class<?> t) {
		if (t == void.class)
			return null;
		if (t == boolean.class)
			return false;
		if (t == int.class)
			return 0;
		if (t == long.class)
			return 0L;
		if (t == float.class)
			return 0f;
		if (t == double.class)
			return 0d;
		if (t == byte.class)
			return (byte) 0;
		if (t == short.class)
			return (short) 0;
		if (t == char.class)
			return (char) 0;
		if (t.isArray())
			return java.lang.reflect.Array.newInstance(t.getComponentType(), 0);
		if (t == List.class)
			return new ArrayList<>();
		if (t == Map.class)
			return new HashMap<>();
		if (t == String.class)
			return null;
		/* another service interface (a session, a controller): a stand-in too */
		if (t.isInterface() && IInterface.class.isAssignableFrom(t))
			return new StandIn("(" + t.getSimpleName() + ")").queryLocalInterface(t.getName());
		if (t.getName().equals("android.content.pm.ParceledListSlice")) {
			try {
				return t.getConstructor(List.class).newInstance(Collections.emptyList());
			} catch (Throwable e) {
				return null;
			}
		}
		return null;
	}

	/** a stand-in binder whose local object implements the interface it is asked for */
	static final class StandIn extends Binder {
		final String name;
		final Map<String, IInterface> locals = new HashMap<>();

		StandIn(String name) {
			this.name = name;
		}

		@Override
		public IInterface queryLocalInterface(String descriptor) {
			IInterface local = locals.get(descriptor);
			if (local != null)
				return local;
			try {
				Class<?> itf = Class.forName(descriptor);
				final IBinder self = this;
				local = (IInterface) Proxy.newProxyInstance(itf.getClassLoader(), new Class<?>[] {itf},
															 new Handler(name, descriptor, self));
				locals.put(descriptor, local);
				return local;
			} catch (Throwable e) {
				Log.w(TAG, "no stand-in for " + descriptor + ": " + e);
				return null;
			}
		}
	}

	static final class Handler implements InvocationHandler {
		final String service, itf;
		final IBinder binder;

		Handler(String service, String itf, IBinder binder) {
			this.service = service;
			this.itf = itf;
			this.binder = binder;
		}

		@Override
		public Object invoke(Object proxy, Method m, Object[] args) throws Throwable {
			String name = m.getName();
			if (name.equals("asBinder"))
				return binder;
			if (m.getDeclaringClass() == Object.class) {
				if (name.equals("hashCode"))
					return System.identityHashCode(proxy);
				if (name.equals("equals"))
					return proxy == args[0];
				if (name.equals("toString"))
					return "StandIn[" + itf + "]";
			}
			Answer a = answers.get(itf + "." + name);
			if (a == null)
				a = answers.get("*." + name);
			if (a != null) {
				Object v = a.answer(m, args);
				if (v != DEFAULT)
					return v;
			}
			return neutral(m.getReturnType());
		}
	}

	static Object component(android.content.pm.ComponentInfo[] list, Object[] args) {
		if (list == null || args == null || !(args[0] instanceof android.content.ComponentName))
			return DEFAULT;
		android.content.ComponentName cn = (android.content.ComponentName) args[0];
		for (android.content.pm.ComponentInfo ci : list)
			if (ci.name.equals(cn.getClassName()) && ci.packageName.equals(cn.getPackageName()))
				return ci;
		return DEFAULT;
	}

	static void answer(String key, Answer a) {
		answers.put(key, a);
	}

	/** the standing answers: permissions, features, the app's own package */
	static void defaults() {
		Answer granted = (m, a) -> m.getReturnType() == int.class ? 0 /* PERMISSION_GRANTED */ : DEFAULT;
		answer("*.checkPermission", granted);
		answer("*.checkUidPermission", granted);
		answer("*.checkPermissionWithToken", granted);
		answer("*.checkComponentPermission", granted);
		answer("android.view.IWindowManager.hasNavigationBar", (m, a) -> false);
		answer("android.content.pm.IPackageManager.getApplicationInfo", (m, a) -> app != null
			&& app.packageName.equals(a[0]) ? app.applicationInfo : DEFAULT);
		answer("android.content.pm.IPackageManager.getPackageInfo", (m, a) -> app != null
			&& app.packageName.equals(a[0]) ? app : DEFAULT);
		/* the APK's own components, by ComponentName */
		answer("android.content.pm.IPackageManager.getActivityInfo", (m, a) -> component(app == null ? null : app.activities, a));
		answer("android.content.pm.IPackageManager.getServiceInfo", (m, a) -> component(app == null ? null : app.services, a));
		answer("android.content.pm.IPackageManager.getReceiverInfo", (m, a) -> component(app == null ? null : app.receivers, a));
		answer("android.content.pm.IPackageManager.getProviderInfo", (m, a) -> component(app == null ? null : app.providers, a));
		answer("android.content.pm.IPackageManager.getPackagesForUid",
			   (m, a) -> app != null ? new String[] {app.packageName} : DEFAULT);
		answer("android.content.pm.IPackageManager.getNameForUid",
			   (m, a) -> app != null ? app.packageName : DEFAULT);
		answer("android.content.pm.IPackageManager.isPackageAvailable", (m, a) -> true);
		answer("android.os.IUserManager.isUserUnlocked", (m, a) -> true);
		answer("android.os.IUserManager.isUserUnlockingOrUnlocked", (m, a) -> true);
		answer("android.os.IUserManager.isUserRunning", (m, a) -> true);
		/* audio: every stream at 7 of 15, nothing muted */
		answer("android.media.IAudioService.getStreamVolume", (m, a) -> 7);
		answer("android.media.IAudioService.getStreamMaxVolume", (m, a) -> 15);
		answer("android.media.IAudioService.getStreamMinVolume", (m, a) -> 0);
		answer("android.media.IAudioService.getLastAudibleStreamVolume", (m, a) -> 7);
		answer("android.media.IAudioService.isStreamMute", (m, a) -> false);
		answer("android.media.IAudioService.isMasterMute", (m, a) -> false);
		answer("android.media.IAudioService.getRingerModeExternal", (m, a) -> 2); /* RINGER_MODE_NORMAL */
		answer("android.media.IAudioService.getRingerModeInternal", (m, a) -> 2);
		answer("android.os.IPowerManager.isInteractive", (m, a) -> true);
		answer("android.os.IPowerManager.isScreenOn", (m, a) -> true);
	}

	static final String[] NAMES = {
		"window", "activity", "activity_task", "package", "display", "input", "input_method", "power",
		"user", "appops", "permission", "permissionmgr", "uimode", "accessibility", "audio", "alarm",
		"notification", "connectivity", "wifi", "batterystats", "battery", "device_policy", "content",
		"clipboard", "statusbar", "textservices", "telephony.registry", "phone", "isub", "vibrator",
		"vibrator_manager", "sensorservice", "account", "jobscheduler", "usagestats", "storage", "mount",
		"autofill", "content_capture", "graphicsstats", "font", "locale", "game", "media_session",
		"media_router", "deviceidle", "dropbox", "network_management", "netpolicy", "netstats",
		"country_detector", "location", "trust", "keystore", "lock_settings", "role", "shortcut",
		"overlay", "platform_compat", "settings", "app_hibernation", "wallpaper", "search", "dreams",
		"sensor_privacy", "biometric", "fingerprint", "face", "credential", "virtualdevice",
		"translation", "selection_toolbar", "app_prediction", "slice", "people", "contextual_search",
		"device_state", "permission_checker", "legacy_permission", "persistent_data_block",
		"package_native", "mediaprojection", "media_resource_monitor", "camera", "time_detector",
		"time_zone_detector", "tethering", "vpn_management", "ethernet", "nearby", "bluetooth_manager",
		"uwb", "nfc", "appwidget", "restrictions", "crossprofileapps", "launcherapps", "tare",
		"system_config", "texttospeech", "speech_recognition", "voiceinteraction", "rollback",
	};

	/** ServiceManager's cache, answering every name with a stand-in */
	static final class AllServices extends HashMap<String, IBinder> {
		@Override
		public IBinder get(Object key) {
			IBinder b = super.get(key);
			if (b == null && key instanceof String) {
				b = new StandIn((String) key);
				super.put((String) key, b);
			}
			return b;
		}
	}

	/** stand-ins into ServiceManager's cache (where getService looks first) */
	public static void install(PackageInfo appInfo) throws Exception {
		app = appInfo;
		defaults();
		Class<?> sm = Class.forName("android.os.ServiceManager");
		Field cacheField = sm.getDeclaredField("sCache");
		cacheField.setAccessible(true);
		@SuppressWarnings("unchecked")
		Map<String, IBinder> cache = (Map<String, IBinder>) cacheField.get(null);
		AllServices all = new AllServices();
		all.putAll(cache);
		for (String n : NAMES)
			all.put(n, new StandIn(n));
		try {
			cacheField.set(null, all);
		} catch (Throwable e) {
			/* a final cache: the named services only */
			cache.putAll(all);
		}
		Log.i(TAG, all.size() + " services stood in");
	}
}
