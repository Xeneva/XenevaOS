/*
 * xeneva.apphost.Storage -- XenevaOS's storage as an Android app sees it:
 * the storage volumes (StorageManager, Environment) and the media store
 * (MediaStore, content://media), in the app's own process.
 *
 * On Android the media provider (com.android.providers.media) scans
 * shared storage and answers MediaStore's URIs; StorageManager lists the
 * volumes. Here the volume is XenevaOS's file system itself, under
 * Android's name for it: the kernel takes /storage/emulated/0 (and
 * /sdcard) off every path an app passes, so /storage/emulated/0/music is
 * XenevaOS's /music.
 *
 *   primary volume    /storage/emulated/0 = /  (Environment.getExternalStorageDirectory)
 *   media             every folder of the root file system (the RAM disk)
 *                     and of the other mounted volumes (/a, /b, ...: USB
 *                     sticks, partitions), except Android's own trees and
 *                     XenevaOS's UI assets (SKIP)
 *
 * The scan reads each file's tags (ID3v2/ID3v1 for MP3, RIFF INFO for WAV)
 * and duration; the provider answers queries on audio media, albums,
 * artists, images and files with the columns MediaStore defines, filters
 * by simple selections (col = ?, !=, <, >, LIKE, joined by AND), sorts,
 * and opens a file read only for MediaPlayer or an image loader.
 */

package xeneva.apphost;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.content.pm.ProviderInfo;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.graphics.BitmapFactory;
import android.net.Uri;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.os.UserHandle;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.RandomAccessFile;
import java.lang.reflect.Constructor;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

public final class Storage {
	static final String PRIMARY = "/storage/emulated/0"; /* XenevaOS's "/" (KernelAA64/Hal/linux_abi.c) */
	/* top-level folders that hold no user media: Android's system trees,
	 * the app packages and their data, generated file systems, boot files,
	 * XenevaOS's icons */
	static final java.util.Set<String> SKIP = new java.util.HashSet<>(Arrays.asList(
		"system", "system_ext", "vendor", "product", "odm", "apex", "apps", "data", "proc", "dev", "sys",
		"linkerconfig", "etc", "java", "efi", "icons", "appdata", "lost+found"));
	static final int MAX_DEPTH = 8;
	static final int MAX_FILES = 50000; /* entries visited, a bound on the scan's time */
	static final String AUTHORITY = "media";

	/* MediaStore.Files.FileColumns.MEDIA_TYPE */
	static final int MEDIA_TYPE_NONE = 0, MEDIA_TYPE_IMAGE = 1, MEDIA_TYPE_AUDIO = 2;

	/** one scanned file: MediaStore's columns, by name */
	static final class Item {
		long id;
		int type;
		final Map<String, Object> cols = new LinkedHashMap<>();

		Object get(String c) {
			if (c.equals("_id"))
				return id;
			return cols.get(c);
		}
	}

	static List<Item> items;
	static final Map<Long, Item> byId = new HashMap<>();

	/* ---- volumes ---- */

	/** StorageManager's volume list: one primary volume, XenevaOS's root */
	static Object volumes() throws Throwable {
		Class<?> sv = Class.forName("android.os.storage.StorageVolume");
		Constructor<?> k = sv.getConstructor(String.class, File.class, File.class, String.class, boolean.class,
											  boolean.class, boolean.class, boolean.class, boolean.class, long.class,
											  UserHandle.class, java.util.UUID.class, String.class, String.class);
		Object v = k.newInstance("primary", new File(PRIMARY), new File(PRIMARY), "XenevaOS", true, false, false, false,
								 false, 0L, Process.myUserHandle(), null, null, "mounted");
		Object arr = java.lang.reflect.Array.newInstance(sv, 1);
		java.lang.reflect.Array.set(arr, 0, v);
		return arr;
	}

	/* ---- the scan ---- */

	static synchronized List<Item> scan() {
		if (items != null)
			return items;
		long t0 = System.currentTimeMillis();
		List<Item> found = new ArrayList<>();
		java.util.Set<String> seen = new java.util.HashSet<>();
		int[] budget = {MAX_FILES};
		for (File root : roots())
			walk(root, found, 0, seen, budget);
		long id = 1;
		byId.clear();
		for (Item it : found) {
			it.id = id++;
			byId.put(it.id, it);
		}
		/* albums and artists: ids by name, in order of appearance */
		Map<String, Long> albums = new HashMap<>(), artists = new HashMap<>();
		for (Item it : found) {
			if (it.type != MEDIA_TYPE_AUDIO)
				continue;
			String album = (String) it.cols.get("album"), artist = (String) it.cols.get("artist");
			Long al = albums.get(album);
			if (al == null)
				albums.put(album, al = (long) albums.size() + 1);
			Long ar = artists.get(artist);
			if (ar == null)
				artists.put(artist, ar = (long) artists.size() + 1);
			it.cols.put("album_id", al);
			it.cols.put("artist_id", ar);
		}
		items = found;
		int audio = 0;
		for (Item it : found)
			if (it.type == MEDIA_TYPE_AUDIO)
				audio++;
		Map<String, Integer> folders = new java.util.TreeMap<>();
		for (Item it : found) {
			String parent = new File((String) it.cols.get("_data")).getParent();
			folders.merge(parent == null ? "/" : parent.replace(PRIMARY, "~"), 1, Integer::sum);
		}
		AppHost.say("media store: " + audio + " audio, " + (found.size() - audio) + " images in " + folders +
					" (" + (System.currentTimeMillis() - t0) + " ms)");
		return items;
	}

	/** the root file system, and every other mounted volume (/a .. /z) */
	static List<File> roots() {
		List<File> r = new ArrayList<>();
		r.add(new File(PRIMARY));
		for (char c = 'a'; c <= 'z'; c++) {
			File m = new File("/" + c);
			if (m.isDirectory())
				r.add(m);
		}
		return r;
	}

	static void walk(File dir, List<Item> out, int depth, java.util.Set<String> seen, int[] budget) {
		if (depth > MAX_DEPTH || budget[0] <= 0 || !seen.add(dir.getPath().toLowerCase(Locale.ROOT)))
			return;
		File[] list = dir.listFiles();
		if (list == null)
			return;
		Arrays.sort(list, Comparator.comparing(f -> f.getName().toLowerCase(Locale.ROOT)));
		for (File f : list) {
			if (--budget[0] <= 0)
				return;
			String name = f.getName();
			if (name.startsWith(".") || name.equals("..") ||
				(depth == 0 && dir.getPath().equals(PRIMARY) && SKIP.contains(name.toLowerCase(Locale.ROOT))))
				continue;
			if (f.isDirectory()) {
				walk(f, out, depth + 1, seen, budget);
				continue;
			}
			String mime = mimeOf(name);
			if (mime == null)
				continue;
			try {
				out.add(mime.startsWith("audio/") ? audio(f, mime) : image(f, mime));
			} catch (Throwable e) {
				AppHost.say("media store: " + f + ": " + e);
			}
		}
	}

	static String mimeOf(String name) {
		String n = name.toLowerCase(Locale.ROOT);
		if (n.endsWith(".mp3"))
			return "audio/mpeg";
		if (n.endsWith(".wav"))
			return "audio/x-wav";
		if (n.endsWith(".jpg") || n.endsWith(".jpeg"))
			return "image/jpeg";
		if (n.endsWith(".png"))
			return "image/png";
		if (n.endsWith(".bmp"))
			return "image/bmp";
		if (n.endsWith(".gif"))
			return "image/gif";
		if (n.endsWith(".webp"))
			return "image/webp";
		return null;
	}

	static void common(Item it, File f, String mime, int type) {
		String name = f.getName();
		String parent = f.getParentFile() != null ? f.getParentFile().getPath() : "/";
		it.type = type;
		it.cols.put("_data", f.getPath());
		it.cols.put("_display_name", name);
		it.cols.put("_size", f.length());
		it.cols.put("mime_type", mime);
		long modified = f.lastModified() / 1000;
		it.cols.put("date_added", modified);
		it.cols.put("date_modified", modified);
		it.cols.put("media_type", type);
		it.cols.put("bucket_id", (long) parent.toLowerCase(Locale.ROOT).hashCode());
		it.cols.put("bucket_display_name", new File(parent).getName());
		it.cols.put("relative_path", parent.length() > 1 ? parent.substring(1) + "/" : "");
		it.cols.put("volume_name", "external_primary");
		it.cols.put("is_pending", 0);
		it.cols.put("is_trashed", 0);
		it.cols.put("is_favorite", 0);
		it.cols.put("is_download", 0);
		it.cols.put("owner_package_name", null);
		String title = name.lastIndexOf('.') > 0 ? name.substring(0, name.lastIndexOf('.')) : name;
		it.cols.put("title", title);
	}

	static Item image(File f, String mime) {
		Item it = new Item();
		common(it, f, mime, MEDIA_TYPE_IMAGE);
		BitmapFactory.Options o = new BitmapFactory.Options();
		o.inJustDecodeBounds = true;
		BitmapFactory.decodeFile(f.getPath(), o);
		it.cols.put("width", o.outWidth > 0 ? o.outWidth : 0);
		it.cols.put("height", o.outHeight > 0 ? o.outHeight : 0);
		it.cols.put("orientation", 0);
		it.cols.put("datetaken", f.lastModified());
		return it;
	}

	static Item audio(File f, String mime) throws Exception {
		Item it = new Item();
		common(it, f, mime, MEDIA_TYPE_AUDIO);
		Map<String, String> tags = new HashMap<>();
		long duration = 0;
		try (RandomAccessFile in = new RandomAccessFile(f, "r")) {
			if (mime.equals("audio/mpeg")) {
				long audioStart = id3v2(in, tags);
				if (tags.get("title") == null)
					id3v1(in, tags);
				duration = mp3Duration(in, audioStart);
			} else
				duration = wav(in, tags);
		}
		String title = tags.get("title");
		if (title != null && !title.isEmpty())
			it.cols.put("title", title);
		String artist = nonEmpty(tags.get("artist"), "<unknown>");
		String album = nonEmpty(tags.get("album"), new File(f.getParent()).getName());
		it.cols.put("artist", artist);
		it.cols.put("album", album);
		it.cols.put("album_artist", tags.get("album_artist"));
		it.cols.put("composer", tags.get("composer"));
		it.cols.put("genre", tags.get("genre"));
		it.cols.put("track", parseLead(tags.get("track")));
		it.cols.put("year", parseLead(tags.get("year")));
		it.cols.put("duration", duration);
		it.cols.put("is_music", 1);
		it.cols.put("is_alarm", 0);
		it.cols.put("is_ringtone", 0);
		it.cols.put("is_notification", 0);
		it.cols.put("is_podcast", 0);
		it.cols.put("is_audiobook", 0);
		it.cols.put("is_recording", 0);
		it.cols.put("bookmark", 0);
		it.cols.put("title_key", key((String) it.cols.get("title")));
		it.cols.put("artist_key", key(artist));
		it.cols.put("album_key", key(album));
		return it;
	}

	static String nonEmpty(String s, String fallback) {
		return s == null || s.trim().isEmpty() ? fallback : s.trim();
	}

	static String key(String s) {
		return s == null ? null : s.toLowerCase(Locale.ROOT);
	}

	static int parseLead(String s) {
		if (s == null)
			return 0;
		int v = 0, i = 0;
		while (i < s.length() && Character.isDigit(s.charAt(i)) && i < 9)
			v = v * 10 + (s.charAt(i++) - '0');
		return v;
	}

	/* ---- tags ---- */

	static final Map<String, String> ID3_FRAMES = new HashMap<>();
	static {
		String[][] f = {{"TIT2", "title"},	{"TPE1", "artist"},	 {"TALB", "album"},	 {"TPE2", "album_artist"},
						{"TCOM", "composer"}, {"TCON", "genre"},	 {"TRCK", "track"},	 {"TYER", "year"},
						{"TDRC", "year"},	  {"TT2", "title"},		 {"TP1", "artist"},	 {"TAL", "album"},
						{"TP2", "album_artist"}, {"TCM", "composer"}, {"TCO", "genre"}, {"TRK", "track"},
						{"TYE", "year"}};
		for (String[] p : f)
			ID3_FRAMES.put(p[0], p[1]);
	}

	static int syncsafe(byte[] b, int at) {
		return ((b[at] & 0x7f) << 21) | ((b[at + 1] & 0x7f) << 14) | ((b[at + 2] & 0x7f) << 7) | (b[at + 3] & 0x7f);
	}

	static int be(byte[] b, int at, int n) {
		int v = 0;
		for (int i = 0; i < n; i++)
			v = (v << 8) | (b[at + i] & 0xff);
		return v;
	}

	/** the ID3v2 text frames wanted; the offset where the audio starts */
	static long id3v2(RandomAccessFile in, Map<String, String> tags) throws Exception {
		byte[] h = new byte[10];
		in.seek(0);
		if (in.read(h) != 10 || h[0] != 'I' || h[1] != 'D' || h[2] != '3')
			return 0;
		int ver = h[3];
		long end = 10 + (long) syncsafe(h, 6);
		long pos = 10;
		if ((h[5] & 0x40) != 0 && ver >= 3) { /* extended header */
			byte[] e = new byte[4];
			in.seek(pos);
			in.readFully(e);
			pos += ver == 4 ? syncsafe(e, 0) : be(e, 0, 4) + 4;
		}
		int idLen = ver == 2 ? 3 : 4, hdrLen = ver == 2 ? 6 : 10;
		byte[] fh = new byte[hdrLen];
		while (pos + hdrLen <= end) {
			in.seek(pos);
			in.readFully(fh);
			if (fh[0] == 0)
				break; /* padding */
			String id = new String(fh, 0, idLen, StandardCharsets.ISO_8859_1);
			int size = ver == 2 ? be(fh, 3, 3) : ver == 4 ? syncsafe(fh, 4) : be(fh, 4, 4);
			if (size <= 0 || pos + hdrLen + size > end)
				break;
			String col = ID3_FRAMES.get(id);
			if (col != null && size < 4096 && tags.get(col) == null) {
				byte[] body = new byte[size];
				in.readFully(body);
				String v = id3Text(body);
				if (v != null && !v.isEmpty())
					tags.put(col, v);
			}
			pos += hdrLen + size;
		}
		return end + ((h[5] & 0x10) != 0 ? 10 : 0);
	}

	static String id3Text(byte[] b) {
		if (b.length < 2)
			return null;
		int enc = b[0];
		java.nio.charset.Charset cs = enc == 1	 ? StandardCharsets.UTF_16
									  : enc == 2 ? StandardCharsets.UTF_16BE
									  : enc == 3 ? StandardCharsets.UTF_8
												 : StandardCharsets.ISO_8859_1;
		String s = new String(b, 1, b.length - 1, cs);
		int z = s.indexOf('\0');
		if (z >= 0)
			s = s.substring(0, z);
		return s.trim();
	}

	static void id3v1(RandomAccessFile in, Map<String, String> tags) throws Exception {
		if (in.length() < 128)
			return;
		byte[] t = new byte[128];
		in.seek(in.length() - 128);
		in.readFully(t);
		if (t[0] != 'T' || t[1] != 'A' || t[2] != 'G')
			return;
		String[] cols = {"title", "artist", "album", "year"};
		int[][] at = {{3, 30}, {33, 30}, {63, 30}, {93, 4}};
		for (int i = 0; i < cols.length; i++) {
			String v = new String(t, at[i][0], at[i][1], StandardCharsets.ISO_8859_1);
			int z = v.indexOf('\0');
			v = (z >= 0 ? v.substring(0, z) : v).trim();
			if (!v.isEmpty() && tags.get(cols[i]) == null)
				tags.put(cols[i], v);
		}
	}

	static final int[][] MP3_KBPS = {
		/* MPEG-1 layer III */ {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0},
		/* MPEG-2/2.5 layer III */ {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0}};
	static final int[][] MP3_HZ = {{44100, 48000, 32000}, {22050, 24000, 16000}, {11025, 12000, 8000}};

	/** an MP3's length: from its Xing/Info frame count, else by its first frame's bit rate */
	static long mp3Duration(RandomAccessFile in, long start) throws Exception {
		byte[] b = new byte[8192];
		in.seek(start);
		int n = in.read(b);
		for (int i = 0; i + 4 <= n; i++) {
			if ((b[i] & 0xff) != 0xff || (b[i + 1] & 0xe0) != 0xe0)
				continue;
			int verBits = (b[i + 1] >> 3) & 3, layer = (b[i + 1] >> 1) & 3;
			int rate = (b[i + 2] >> 4) & 15, hzIdx = (b[i + 2] >> 2) & 3;
			if (verBits == 1 || layer != 1 || rate == 0 || rate == 15 || hzIdx == 3)
				continue;
			boolean mpeg1 = verBits == 3;
			int hz = MP3_HZ[verBits == 3 ? 0 : verBits == 2 ? 1 : 2][hzIdx];
			int spf = mpeg1 ? 1152 : 576;
			boolean mono = ((b[i + 3] >> 6) & 3) == 3;
			int side = mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17);
			int x = i + 4 + side;
			if (x + 12 <= n && (match(b, x, "Xing") || match(b, x, "Info")) && (b[x + 7] & 1) != 0) {
				long frames = be(b, x + 8, 4) & 0xffffffffL;
				return frames * spf * 1000 / hz;
			}
			int kbps = MP3_KBPS[mpeg1 ? 0 : 1][rate];
			long bytes = in.length() - start - i;
			return bytes * 8 / kbps;
		}
		return 0;
	}

	static boolean match(byte[] b, int at, String s) {
		for (int i = 0; i < s.length(); i++)
			if (b[at + i] != s.charAt(i))
				return false;
		return true;
	}

	static int le(byte[] b, int at, int n) {
		int v = 0;
		for (int i = n - 1; i >= 0; i--)
			v = (v << 8) | (b[at + i] & 0xff);
		return v;
	}

	/** a WAV's length, and its RIFF INFO tags */
	static long wav(RandomAccessFile in, Map<String, String> tags) throws Exception {
		byte[] h = new byte[12];
		in.seek(0);
		if (in.read(h) != 12 || !match(h, 0, "RIFF") || !match(h, 8, "WAVE"))
			return 0;
		long pos = 12, len = in.length(), dataLen = 0;
		int byteRate = 0;
		byte[] ch = new byte[8];
		while (pos + 8 <= len) {
			in.seek(pos);
			in.readFully(ch);
			long size = le(ch, 4, 4) & 0xffffffffL;
			if (match(ch, 0, "fmt ") && size >= 16) {
				byte[] f = new byte[16];
				in.readFully(f);
				byteRate = le(f, 8, 4);
			} else if (match(ch, 0, "data"))
				dataLen = Math.min(size, len - pos - 8);
			else if (match(ch, 0, "LIST") && size >= 4 && size < 65536) {
				byte[] l = new byte[(int) size];
				in.readFully(l);
				if (match(l, 0, "INFO"))
					for (int at = 4; at + 8 <= l.length;) {
						String id = new String(l, at, 4, StandardCharsets.ISO_8859_1);
						int sz = le(l, at + 4, 4);
						if (sz < 0 || at + 8 + sz > l.length)
							break;
						String col = id.equals("INAM") ? "title" : id.equals("IART") ? "artist"
							: id.equals("IPRD") ? "album" : id.equals("IGNR") ? "genre" : null;
						if (col != null) {
							String v = new String(l, at + 8, sz, StandardCharsets.ISO_8859_1);
							int z = v.indexOf('\0');
							tags.put(col, (z >= 0 ? v.substring(0, z) : v).trim());
						}
						at += 8 + sz + (sz & 1);
					}
			}
			pos += 8 + size + (size & 1);
		}
		return byteRate > 0 ? dataLen * 1000 / byteRate : 0;
	}

	/* ---- the provider ---- */

	static Provider provider;

	/** the ContentProviderHolder the activity manager gives for "media" */
	static synchronized Object holder(Context context) throws Throwable {
		ProviderInfo pi = new ProviderInfo();
		pi.authority = AUTHORITY;
		pi.packageName = "com.android.providers.media";
		pi.name = Provider.class.getName();
		pi.exported = true;
		pi.applicationInfo = new ApplicationInfo();
		pi.applicationInfo.packageName = pi.packageName;
		pi.applicationInfo.uid = Process.myUid();
		if (provider == null) {
			provider = new Provider();
			provider.attachInfo(context, pi);
		}
		Object holder = Class.forName("android.app.ContentProviderHolder")
			.getConstructor(ProviderInfo.class)
			.newInstance(pi);
		AppHost.set(holder, "provider", AppHost.call(provider, "getIContentProvider"));
		AppHost.set(holder, "noReleaseNeeded", true);
		return holder;
	}

	/** a XenevaOS path as an app names it (/music -> /storage/emulated/0/music) */
	static String appPath(String path) {
		if (path.startsWith(PRIMARY + "/") || path.equals(PRIMARY) || !path.startsWith("/"))
			return path;
		if (path.length() >= 2 && Character.isLetter(path.charAt(1)) && (path.length() == 2 || path.charAt(2) == '/'))
			return path; /* another volume: /a, /b ... */
		return path.equals("/") ? PRIMARY : PRIMARY + path;
	}

	/** the content:// URI of a scanned file, or null */
	static Uri uriOf(String path) {
		path = appPath(path);
		for (Item it : scan())
			if (((String) it.cols.get("_data")).equalsIgnoreCase(path))
				return Uri.parse("content://media/external/" + (it.type == MEDIA_TYPE_AUDIO ? "audio" : "images") +
								 "/media/" + it.id);
		return null;
	}

	/** the first audio file under a directory, or null */
	static Item firstAudioIn(String dir) {
		dir = appPath(dir);
		String d = dir.endsWith("/") ? dir : dir + "/";
		for (Item it : scan())
			if (it.type == MEDIA_TYPE_AUDIO && ((String) it.cols.get("_data")).toLowerCase(Locale.ROOT)
														  .startsWith(d.toLowerCase(Locale.ROOT)))
				return it;
		return null;
	}

	static final String[] AUDIO_COLUMNS = {
		"_id", "_data", "_display_name", "_size", "mime_type", "title", "artist", "album", "album_id", "artist_id",
		"album_artist", "composer", "genre", "duration", "track", "year", "date_added", "date_modified", "is_music",
		"is_alarm", "is_ringtone", "is_notification", "is_podcast", "is_audiobook", "is_recording", "bookmark",
		"title_key", "artist_key", "album_key", "media_type", "bucket_id", "bucket_display_name", "relative_path",
		"volume_name", "is_pending", "is_trashed", "is_favorite", "is_download", "owner_package_name"};
	static final String[] IMAGE_COLUMNS = {
		"_id", "_data", "_display_name", "_size", "mime_type", "title", "width", "height", "orientation",
		"datetaken", "date_added", "date_modified", "media_type", "bucket_id", "bucket_display_name",
		"relative_path", "volume_name", "is_pending", "is_trashed", "is_favorite", "is_download",
		"owner_package_name"};
	static final String[] FILE_COLUMNS = {
		"_id", "_data", "_display_name", "_size", "mime_type", "title", "media_type", "date_added",
		"date_modified", "bucket_id", "bucket_display_name", "relative_path", "volume_name", "is_pending",
		"is_trashed", "is_favorite", "is_download", "owner_package_name"};
	static final String[] ALBUM_COLUMNS = {"_id", "album_id", "album", "artist", "artist_id", "album_key",
										   "artist_key", "numsongs", "numsongs_by_artist", "first_year",
										   "last_year", "minyear", "maxyear", "album_art"};
	static final String[] ARTIST_COLUMNS = {"_id", "artist", "artist_key", "number_of_albums",
											"number_of_tracks"};

	/** a URI's table: what kind of rows, and the id it names (or -1) */
	static final class Target {
		String table; /* audio, images, files, albums, artists, none */
		long id = -1;
	}

	static Target target(Uri uri) {
		Target t = new Target();
		t.table = "none";
		List<String> s = uri.getPathSegments();
		/* <volume>/audio/media[/id], <volume>/audio/albums[/id], <volume>/audio/artists[/id],
		 * <volume>/images/media[/id], <volume>/file[/id], <volume>/downloads */
		if (s.size() < 2)
			return t;
		String vol = s.get(0);
		boolean internal = vol.equals("internal");
		int idAt;
		if (s.get(1).equals("audio") && s.size() >= 3) {
			String k = s.get(2);
			t.table = k.equals("media") ? "audio" : k.equals("albums") ? "albums" : k.equals("artists") ? "artists" : "none";
			idAt = 3;
		} else if (s.get(1).equals("images") && s.size() >= 3 && s.get(2).equals("media")) {
			t.table = "images";
			idAt = 3;
		} else if (s.get(1).equals("file") || s.get(1).equals("files") || s.get(1).equals("object")) {
			t.table = "files";
			idAt = 2;
		} else
			return t;
		if (internal)
			t.table = "empty:" + t.table; /* no system sounds here */
		if (s.size() > idAt) {
			try {
				t.id = Long.parseLong(s.get(idAt));
			} catch (NumberFormatException e) {
				t.table = "none";
			}
		}
		return t;
	}

	/* ---- selections: SQL WHERE clauses ----
	 * col op value (=, ==, !=, <>, <, >, <=, >=, LIKE, GLOB), col IS [NOT] NULL,
	 * col [NOT] IN (v, ...), joined by AND / OR / NOT with parentheses;
	 * values are ?, 'text', numbers or NULL. A term this does not understand
	 * filters nothing (its ? arguments are still used up in order). */

	interface Filter {
		boolean test(Item it);
	}

	static final Pattern TOKEN = Pattern.compile(
		"\\s*(?:('(?:[^']|'')*')|(-?\\d+(?:\\.\\d+)?)|([A-Za-z_][A-Za-z0-9_.]*)|(==|!=|<>|<=|>=|[=<>(),?]))");

	static final class Where {
		final List<String> toks = new ArrayList<>();
		final String[] args;
		int at, nextArg;

		Where(String sql, String[] args) {
			this.args = args;
			Matcher m = TOKEN.matcher(sql);
			int pos = 0;
			while (pos < sql.length() && m.find(pos) && m.start() == pos) {
				for (int g = 1; g <= 4; g++)
					if (m.group(g) != null)
						toks.add(m.group(g));
				pos = m.end();
				while (pos < sql.length() && Character.isWhitespace(sql.charAt(pos)))
					pos++;
			}
			if (pos < sql.length())
				toks.add("\u0000" + sql.substring(pos)); /* the rest: not understood */
		}

		String peek() {
			return at < toks.size() ? toks.get(at) : null;
		}

		boolean kw(String k) {
			String t = peek();
			if (t != null && t.equalsIgnoreCase(k)) {
				at++;
				return true;
			}
			return false;
		}

		Object value() {
			String t = peek();
			if (t == null)
				return null;
			at++;
			if (t.equals("?"))
				return args != null && nextArg < args.length ? args[nextArg++] : null;
			if (t.startsWith("'"))
				return t.substring(1, t.length() - 1).replace("''", "'");
			if (t.equalsIgnoreCase("NULL"))
				return null;
			return t;
		}

		Filter expr() {
			Filter f = and();
			while (kw("OR")) {
				Filter a = f, b = and();
				f = it -> a.test(it) || b.test(it);
			}
			return f;
		}

		Filter and() {
			Filter f = unary();
			while (kw("AND")) {
				Filter a = f, b = unary();
				f = it -> a.test(it) && b.test(it);
			}
			return f;
		}

		Filter unary() {
			if (kw("NOT")) {
				Filter f = unary();
				return it -> !f.test(it);
			}
			if (kw("(")) {
				Filter f = expr();
				kw(")");
				return f;
			}
			return term();
		}

		/* skip what is not understood up to the end of this term */
		Filter skip() {
			int depth = 0;
			while (peek() != null) {
				String t = peek();
				if (depth == 0 && (t.equalsIgnoreCase("AND") || t.equalsIgnoreCase("OR") || t.equals(")")))
					break;
				if (t.equals("("))
					depth++;
				else if (t.equals(")"))
					depth--;
				else if (t.equals("?"))
					nextArg++;
				else if (t.startsWith("\u0000"))
					for (char c : t.toCharArray())
						if (c == '?')
							nextArg++;
				at++;
			}
			return it -> true;
		}

		Filter term() {
			String col = peek();
			if (col == null || !Character.isLetter(col.charAt(0)) && col.charAt(0) != '_')
				return skip();
			at++;
			String c = col.contains(".") ? col.substring(col.lastIndexOf('.') + 1) : col;
			if (kw("IS")) {
				boolean not = kw("NOT");
				Object w = value();
				return it -> compare(it.get(c), not ? "IS NOT" : "IS", w);
			}
			boolean not = kw("NOT");
			if (kw("IN")) {
				if (!kw("("))
					return skip();
				List<Object> vs = new ArrayList<>();
				while (peek() != null && !kw(")")) {
					if (kw(","))
						continue;
					vs.add(value());
				}
				return it -> {
					boolean in = false;
					for (Object v : vs)
						in |= compare(it.get(c), "=", v);
					return in != not;
				};
			}
			String op = peek();
			if (op == null)
				return skip();
			String o = op.toUpperCase(Locale.ROOT);
			if (!Arrays.asList("=", "==", "!=", "<>", "<", ">", "<=", ">=", "LIKE", "GLOB").contains(o))
				return skip();
			at++;
			Object w = value();
			String fo = o.equals("GLOB") ? "GLOB" : o;
			return it -> compare(it.get(c), fo, w) != not;
		}
	}

	static Filter filter(String selection, String[] args) {
		if (selection == null || selection.trim().isEmpty())
			return it -> true;
		Where w = new Where(selection, args);
		Filter f = w.expr();
		return f;
	}

	static boolean compare(Object have, String op, Object want) {
		if (op.equals("IS"))
			return want == null ? have == null : String.valueOf(have).equals(String.valueOf(want));
		if (op.equals("IS NOT"))
			return want == null ? have != null : !String.valueOf(have).equals(String.valueOf(want));
		if (have == null || want == null)
			return false;
		if (op.equals("GLOB")) {
			String re = Pattern.quote(String.valueOf(want)).replace("*", "\\E.*\\Q").replace("?", "\\E.\\Q");
			return String.valueOf(have).matches(re);
		}
		if (op.equals("LIKE")) {
			String re = Pattern.quote(String.valueOf(want).toLowerCase(Locale.ROOT))
							.replace("%", "\\E.*\\Q")
							.replace("_", "\\E.\\Q");
			return String.valueOf(have).toLowerCase(Locale.ROOT).matches(re);
		}
		int c = cmp(have, want);
		switch (op) {
		case "=":
		case "==":
			return c == 0;
		case "!=":
		case "<>":
			return c != 0;
		case "<":
			return c < 0;
		case ">":
			return c > 0;
		case "<=":
			return c <= 0;
		default:
			return c >= 0;
		}
	}

	static int cmp(Object a, Object b) {
		if (a instanceof Number || b instanceof Number) {
			try {
				double x = Double.parseDouble(String.valueOf(a)), y = Double.parseDouble(String.valueOf(b));
				return Double.compare(x, y);
			} catch (NumberFormatException e) {
			}
		}
		return String.valueOf(a).compareToIgnoreCase(String.valueOf(b));
	}

	/** "col [ASC|DESC][, ...] [LIMIT n]": the order, and a row limit (-1: none) */
	static int sort(List<Map<String, Object>> rows, String order) {
		if (order == null || order.trim().isEmpty())
			return -1;
		int limit = -1;
		Matcher lm = Pattern.compile("(?i)\\s+LIMIT\\s+(\\d+)\\s*$").matcher(order);
		if (lm.find()) {
			limit = Integer.parseInt(lm.group(1));
			order = order.substring(0, lm.start());
		}
		Comparator<Map<String, Object>> all = null;
		for (String part : order.split(",")) {
			String[] w = part.trim().split("\\s+");
			if (w.length == 0 || w[0].isEmpty())
				continue;
			String col = w[0].contains(".") ? w[0].substring(w[0].lastIndexOf('.') + 1) : w[0];
			boolean desc = w.length > 1 && w[w.length - 1].equalsIgnoreCase("DESC");
			Comparator<Map<String, Object>> one = (a, b) -> {
				Object x = a.get(col), y = b.get(col);
				if (x == null || y == null)
					return x == y ? 0 : x == null ? -1 : 1;
				return cmp(x, y);
			};
			if (desc)
				one = one.reversed();
			all = all == null ? one : all.thenComparing(one);
		}
		if (all != null)
			Collections.sort(rows, all);
		return limit;
	}

	public static final class Provider extends ContentProvider {
		@Override
		public boolean onCreate() {
			return true;
		}

		@Override
		public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs, String sortOrder) {
			Target t = target(uri);
			String table = t.table.startsWith("empty:") ? t.table.substring(6) : t.table;
			boolean empty = t.table.startsWith("empty:") || table.equals("none");
			String[] defaults = table.equals("audio")	   ? AUDIO_COLUMNS
								: table.equals("images")   ? IMAGE_COLUMNS
								: table.equals("albums")   ? ALBUM_COLUMNS
								: table.equals("artists")  ? ARTIST_COLUMNS
														   : FILE_COLUMNS;
			String[] cols = projection != null && projection.length > 0 ? projection : defaults;
			/* "count(*)" and other expressions: by their alias, or as given */
			String[] names = new String[cols.length];
			for (int i = 0; i < cols.length; i++) {
				String c = cols[i].trim();
				Matcher as = Pattern.compile("(?i).*\\s+AS\\s+([A-Za-z_][A-Za-z0-9_]*)$").matcher(c);
				names[i] = as.matches() ? as.group(1) : c;
			}
			MatrixCursor out = new MatrixCursor(names);
			if (empty)
				return out;

			List<Map<String, Object>> rows = new ArrayList<>();
			if (table.equals("albums") || table.equals("artists"))
				rows = groups(table.equals("albums"));
			else {
				Filter f = filter(selection, selectionArgs);
				for (Item it : scan()) {
					if (table.equals("audio") && it.type != MEDIA_TYPE_AUDIO)
						continue;
					if (table.equals("images") && it.type != MEDIA_TYPE_IMAGE)
						continue;
					if (t.id >= 0 && it.id != t.id)
						continue;
					if (!f.test(it))
						continue;
					Map<String, Object> row = new HashMap<>(it.cols);
					row.put("_id", it.id);
					rows.add(row);
				}
			}
			if (table.equals("albums") || table.equals("artists")) {
				Filter f = filter(selection, selectionArgs);
				List<Map<String, Object>> kept = new ArrayList<>();
				for (Map<String, Object> r : rows) {
					Item probe = new Item();
					probe.id = (Long) r.get("_id");
					probe.cols.putAll(r);
					if ((t.id < 0 || probe.id == t.id) && f.test(probe))
						kept.add(r);
				}
				rows = kept;
			}
			int limit = sort(rows, sortOrder);
			int n = 0;
			for (Map<String, Object> r : rows) {
				if (limit >= 0 && n++ >= limit)
					break;
				Object[] v = new Object[cols.length];
				for (int i = 0; i < cols.length; i++) {
					String c = cols[i].trim();
					if (c.toLowerCase(Locale.ROOT).startsWith("count("))
						v[i] = rows.size();
					else
						v[i] = r.get(c.contains(".") ? c.substring(c.lastIndexOf('.') + 1) : names[i]);
				}
				out.addRow(v);
			}
			return out;
		}

		/* albums or artists, from the audio rows */
		List<Map<String, Object>> groups(boolean albums) {
			Map<Long, Map<String, Object>> g = new LinkedHashMap<>();
			for (Item it : scan()) {
				if (it.type != MEDIA_TYPE_AUDIO)
					continue;
				long id = (Long) it.cols.get(albums ? "album_id" : "artist_id");
				Map<String, Object> r = g.get(id);
				if (r == null) {
					r = new HashMap<>();
					r.put("_id", id);
					if (albums) {
						r.put("album_id", id);
						r.put("album", it.cols.get("album"));
						r.put("album_key", it.cols.get("album_key"));
						r.put("artist", it.cols.get("artist"));
						r.put("artist_id", it.cols.get("artist_id"));
						r.put("artist_key", it.cols.get("artist_key"));
						r.put("numsongs", 0);
						r.put("numsongs_by_artist", 0);
						r.put("album_art", null);
						Object y = it.cols.get("year");
						r.put("first_year", y);
						r.put("last_year", y);
						r.put("minyear", y);
						r.put("maxyear", y);
					} else {
						r.put("artist", it.cols.get("artist"));
						r.put("artist_key", it.cols.get("artist_key"));
						r.put("number_of_albums", 0);
						r.put("number_of_tracks", 0);
						r.put("albums", new java.util.HashSet<Object>());
					}
					g.put(id, r);
				}
				if (albums) {
					r.put("numsongs", (Integer) r.get("numsongs") + 1);
					r.put("numsongs_by_artist", (Integer) r.get("numsongs_by_artist") + 1);
				} else {
					r.put("number_of_tracks", (Integer) r.get("number_of_tracks") + 1);
					@SuppressWarnings("unchecked")
					java.util.Set<Object> s = (java.util.Set<Object>) r.get("albums");
					s.add(it.cols.get("album_id"));
					r.put("number_of_albums", s.size());
				}
			}
			return new ArrayList<>(g.values());
		}

		@Override
		public String getType(Uri uri) {
			Target t = target(uri);
			if (t.id >= 0) {
				Item it = byIdScanned(t.id);
				return it != null ? (String) it.cols.get("mime_type") : null;
			}
			switch (t.table) {
			case "audio":
				return "vnd.android.cursor.dir/audio";
			case "images":
				return "vnd.android.cursor.dir/image";
			case "albums":
				return "vnd.android.cursor.dir/albums";
			case "artists":
				return "vnd.android.cursor.dir/artists";
			default:
				return null;
			}
		}

		static Item byIdScanned(long id) {
			scan();
			return byId.get(id);
		}

		@Override
		public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
			Target t = target(uri);
			Item it = t.id >= 0 && !t.table.startsWith("empty:") ? byIdScanned(t.id) : null;
			if (it == null || !(t.table.equals("audio") || t.table.equals("images") || t.table.equals("files")))
				throw new FileNotFoundException("no media at " + uri);
			if (mode != null && (mode.contains("w") || mode.contains("t") || mode.contains("a")))
				throw new FileNotFoundException("XenevaOS media is read only here: " + uri);
			return ParcelFileDescriptor.open(new File((String) it.cols.get("_data")), ParcelFileDescriptor.MODE_READ_ONLY);
		}

		@Override
		public Bundle call(String method, String arg, Bundle extras) {
			Bundle b = new Bundle();
			if ("get_version".equals(method))
				b.putString("android.intent.extra.TEXT", "xeneva-1");
			else if ("get_generation".equals(method))
				b.putLong("android.intent.extra.INDEX", 1L);
			return b;
		}

		@Override
		public Uri insert(Uri uri, ContentValues values) {
			return null; /* nothing is added to XenevaOS's folders from here yet */
		}

		@Override
		public int delete(Uri uri, String selection, String[] selectionArgs) {
			return 0;
		}

		@Override
		public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
			return 0;
		}
	}
}
