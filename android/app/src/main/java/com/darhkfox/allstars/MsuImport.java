package com.darhkfox.allstars;

import android.app.Activity;
import android.content.ClipData;
import android.content.ContentResolver;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import java.io.BufferedInputStream;
import java.io.EOFException;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.zip.ZipEntry;
import java.util.zip.ZipException;
import java.util.zip.ZipInputStream;

/**
 * MSU-1 music packs chosen with the system's file picker and copied into the app's msu folder (which file
 * managers can't open since Android 11). A pack comes as a .zip, as loose files or as a folder; its MSU-1 patch
 * (.bps or .ips) is often a separate download, picked afterwards for a pack that has none.
 *
 * Native code (app_android.cpp) calls pick(), then poll() until it has an answer. The copying runs on its own
 * thread into msu/.adding, which becomes the pack's folder only once everything is there.
 */
final class MsuImport {
    static final int PICK_FILES = 0x534F;
    static final int PICK_FOLDER = 0x5350;

    private static final long ROOM_LEFT = 64L << 20;  // free space kept for the system
    private static final long MAX_PATCH = 16L << 20;

    private static volatile boolean busy = false;     // the picker is open, or files are being copied
    private static volatile boolean copying = false;
    private static volatile boolean stop = false;
    private static volatile long done = 0, total = 0;
    private static volatile String result = null;
    private static File msuDir;
    private static String patchFor = "";              // the pack a patch is picked for (empty: a pack is picked)

    private MsuImport() {}

    /** Something the player is told as it is. */
    private static final class Trouble extends Exception {
        Trouble(String s) { super(s); }
    }

    /** One folder of what was picked: its tracks and patches, copied into `dir`. */
    private static final class Folder {
        File dir;
        int depth, tracks, patches;
        String source = "";
    }

    // ---- called from native code -----------------------------------------------------------------------

    static void pick(final Activity act, String dir, String kind, String pack) {
        if (copying) return;  // (a picker that never answered doesn't stand in the way)
        busy = true;
        stop = false;
        result = null;
        done = total = 0;
        msuDir = new File(dir);
        patchFor = pack;
        final boolean folder = kind.equals("folder");
        act.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                Intent i = new Intent(folder ? Intent.ACTION_OPEN_DOCUMENT_TREE : Intent.ACTION_OPEN_DOCUMENT);
                if (!folder) {
                    i.addCategory(Intent.CATEGORY_OPENABLE);
                    i.setType("*/*");
                    i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
                }
                try {
                    act.startActivityForResult(i, folder ? PICK_FOLDER : PICK_FILES);
                } catch (Exception e) {
                    finish("e" + "This device has no file picker that can be used here.");
                }
            }
        });
    }

    /** "" while the picker is open, "%N" while copying (percent; "%" if it can't be told), then once: "p" and the
     *  pack's name, "x" (nothing picked, or stopped) or "e" and what went wrong. */
    static String poll() {
        if (!busy) return "x";
        String r = result;
        if (r != null) {
            result = null;
            busy = copying = false;
            return r;
        }
        if (!copying) return "";
        long t = total;
        return t > 0 ? "%" + Math.min(99, done * 100 / t) : "%";
    }

    static void stop() { stop = true; }

    // ---- the picker's answer ----------------------------------------------------------------------------

    static void picked(Activity act, final int request, int code, Intent data) {
        final List<Uri> uris = new ArrayList<>();
        if (code == Activity.RESULT_OK && data != null) {
            ClipData clip = data.getClipData();
            if (clip != null) for (int k = 0; k < clip.getItemCount(); k++) uris.add(clip.getItemAt(k).getUri());
            else if (data.getData() != null) uris.add(data.getData());
        }
        if (uris.isEmpty() || msuDir == null) {
            finish("x");
            return;
        }
        final ContentResolver cr = act.getApplicationContext().getContentResolver();
        copying = true;
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                final File tmp = new File(msuDir, ".adding");
                String r;
                try {
                    wipe(tmp);
                    if (!tmp.mkdirs()) throw new Trouble("The app's music folder can't be written to.");
                    Map<String, Folder> found = new LinkedHashMap<>();
                    if (request == PICK_FOLDER) fromFolder(cr, uris.get(0), tmp, found);
                    else fromFiles(cr, uris, tmp, found);
                    r = "p" + (patchFor.isEmpty() ? keepPack(found) : keepPatch(found));
                } catch (Trouble e) {
                    r = "e" + e.getMessage();
                } catch (Throwable e) {
                    if (msuDir.getUsableSpace() < ROOM_LEFT) r = "e" + noRoom(0);
                    else if (e instanceof ZipException || e instanceof EOFException)
                        r = "e" + "That .zip can't be opened here. The download may be incomplete; if other apps can "
                                + "open it, unzip it and add the folder.";
                    else if (e instanceof FileNotFoundException)
                        r = "e" + "That file isn't there any more. It may have been moved or deleted since.";
                    else r = "e" + "It couldn't be read (" + e.getClass().getSimpleName() + ").";
                }
                wipe(tmp);
                finish(stop ? "x" : r);
            }
        }, "msu-import");
        t.start();
    }

    private static void finish(String r) { result = r; }

    /** What an unfinished copy left behind (the app was closed meanwhile). */
    static void tidy(final File dir) {
        if (busy || dir == null) return;
        final File tmp = new File(dir, ".adding");
        if (tmp.exists()) wipe(tmp);
    }

    // ---- reading what was picked ------------------------------------------------------------------------

    private static void fromFiles(ContentResolver cr, List<Uri> uris, File tmp, Map<String, Folder> found)
            throws Exception {
        long sum = 0;
        for (Uri u : uris) sum += Math.max(0, size(cr, u));
        total = sum;
        if (sum > 0 && sum + ROOM_LEFT > msuDir.getUsableSpace()) throw new Trouble(noRoom(sum));
        boolean inner = false;
        int n = 0;
        for (Uri u : uris) {
            final String name = name(cr, u);
            InputStream raw = cr.openInputStream(u);
            if (raw == null) throw new IOException("no stream");
            try (BufferedInputStream in = new BufferedInputStream(new Counted(raw), 1 << 18)) {
                byte[] m = new byte[4];
                in.mark(16);
                int got = 0;
                while (got < 4) {
                    int k = in.read(m, got, 4 - got);
                    if (k <= 0) break;
                    got += k;
                }
                in.reset();
                final String magic = new String(m, 0, got, StandardCharsets.ISO_8859_1);
                if (magic.startsWith("PK")) {
                    inner |= unzip(in, "z" + n, cut(name), tmp, found);
                } else if (magic.startsWith("7z") || magic.equals("Rar!")) {
                    throw new Trouble("That's a .7z or .rar file, which can't be opened here. Unzip it with a file "
                            + "manager first, then add the folder.");
                } else if (magic.equals("BPS1") || magic.equals("PATC")) {
                    final String ext = magic.equals("BPS1") ? ".bps" : ".ips";
                    put(in, name.toLowerCase(Locale.ROOT).endsWith(ext) ? name : name + ext, "p" + n, "", 0, tmp, found);
                } else if (isTrack(name)) {
                    // (tracks picked one by one: together they're the pack, named after them)
                    put(in, name, "t", name.substring(0, name.lastIndexOf('-')), 0, tmp, found);
                }
            }
            n++;
        }
        if (inner && tracks(found) == 0 && patches(found) == 0)
            throw new Trouble("There's another archive inside that .zip. Unzip it with a file manager first, then add "
                    + "the folder.");
    }

    /** A .zip's tracks and patches, folder by folder. True if it holds another archive. */
    private static boolean unzip(InputStream in, String key, String name, File tmp, Map<String, Folder> found)
            throws Exception {
        // (names that aren't UTF-8 are read as Latin-1 rather than refused)
        ZipInputStream z = Build.VERSION.SDK_INT >= 24 ? new ZipInputStream(in, StandardCharsets.ISO_8859_1)
                                                       : new ZipInputStream(in);
        boolean inner = false;
        ZipEntry e;
        while ((e = z.getNextEntry()) != null) {
            if (stop) throw new Trouble("");
            final String path = e.getName().replace('\\', '/');
            if (e.isDirectory() || path.startsWith("__MACOSX/")) continue;
            final int cut = path.lastIndexOf('/');
            final String dir = cut < 0 ? "" : path.substring(0, cut), file = path.substring(cut + 1);
            final String low = file.toLowerCase(Locale.ROOT);
            inner |= low.endsWith(".zip") || low.endsWith(".7z") || low.endsWith(".rar");
            put(z, file, key + "/" + dir, name, depth(dir), tmp, found);
        }
        return inner;
    }

    private static void fromFolder(ContentResolver cr, Uri tree, File tmp, Map<String, Folder> found)
            throws Exception {
        final String root = DocumentsContract.getTreeDocumentId(tree);
        final String name = name(cr, DocumentsContract.buildDocumentUriUsingTree(tree, root));
        List<String[]> docs = new ArrayList<>();  // {folder, name, document id, size}
        list(cr, tree, root, "", 0, docs);
        // the folder with the most tracks is the pack; of the rest only patches are of use
        Map<String, Integer> count = new LinkedHashMap<>();
        boolean archive = false;
        for (String[] d : docs) {
            if (isTrack(d[1])) count.put(d[0], (count.containsKey(d[0]) ? count.get(d[0]) : 0) + 1);
            final String low = d[1].toLowerCase(Locale.ROOT);
            archive |= low.endsWith(".zip") || low.endsWith(".7z") || low.endsWith(".rar");
        }
        String best = null;
        for (Map.Entry<String, Integer> c : count.entrySet())
            if (best == null || c.getValue() > count.get(best)) best = c.getKey();
        if (best == null)
            throw new Trouble(archive ? "That folder has an archive in it, not the tracks themselves. If it's a .zip, "
                    + "use Add Music Pack (Zip File) instead."
                    : "There are no music tracks (.pcm files with a number, like name-1.pcm) in that folder.");
        long sum = 0;
        List<String[]> take = new ArrayList<>();
        for (String[] d : docs)
            if (isTrack(d[1]) ? d[0].equals(best) : isPatch(d[1])) {
                take.add(d);
                sum += Long.parseLong(d[3]);
            }
        total = sum;
        if (sum + ROOM_LEFT > msuDir.getUsableSpace()) throw new Trouble(noRoom(sum));
        final String pack = best.isEmpty() ? name : best.substring(best.lastIndexOf('/') + 1);
        for (String[] d : take) {
            InputStream raw = cr.openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, d[2]));
            if (raw == null) throw new IOException("no stream");
            try (InputStream in = new Counted(raw)) {
                put(in, d[1], "f/" + d[0], pack, depth(d[0]), tmp, found);
            }
        }
    }

    private static void list(ContentResolver cr, Uri tree, String id, String path, int depth, List<String[]> docs)
            throws Exception {
        if (stop) throw new Trouble("");
        List<String[]> dirs = new ArrayList<>();
        final String[] cols = { DocumentsContract.Document.COLUMN_DOCUMENT_ID,
            DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE,
            DocumentsContract.Document.COLUMN_SIZE };
        try (Cursor c = cr.query(DocumentsContract.buildChildDocumentsUriUsingTree(tree, id), cols, null, null, null)) {
            while (c != null && c.moveToNext() && docs.size() < 20000) {
                final String n = c.getString(1);
                if (n == null || n.startsWith(".")) continue;
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(c.getString(2)))
                    dirs.add(new String[] { c.getString(0), n });
                else docs.add(new String[] { path, n, c.getString(0), Long.toString(c.isNull(3) ? 0 : c.getLong(3)) });
            }
        }
        if (depth < 3) for (String[] d : dirs) list(cr, tree, d[0], path.isEmpty() ? d[1] : path + "/" + d[1], depth + 1, docs);
    }

    /** One file, if it's a track or a patch, into its folder's own place (its path in the archive isn't used). */
    private static void put(InputStream in, String file, String key, String source, int depth, File tmp,
                            Map<String, Folder> found) throws Exception {
        final boolean patch = isPatch(file), track = isTrack(file);
        if (!patch && !(track && patchFor.isEmpty())) return;
        Folder f = found.get(key);
        if (f == null) {
            f = new Folder();
            f.dir = new File(tmp, "d" + found.size());
            f.depth = depth;
            f.source = source;
            if (!f.dir.mkdirs()) throw new IOException("no folder");
            found.put(key, f);
        }
        copy(in, new File(f.dir, plain(file)), patch ? MAX_PATCH : Long.MAX_VALUE);
        if (patch) f.patches++;
        else f.tracks++;
    }

    private static void copy(InputStream in, File out, long most) throws Exception {
        try (OutputStream os = new FileOutputStream(out)) {
            byte[] buf = new byte[1 << 17];
            long size = 0, check = 0;
            int n;
            while ((n = in.read(buf)) > 0) {
                if (stop) throw new Trouble("");
                os.write(buf, 0, n);
                size += n;
                if (size > most) throw new Trouble("That patch file is too big to be an MSU-1 patch.");
                if (size >= check) {
                    check = size + (8 << 20);
                    if (msuDir.getUsableSpace() < ROOM_LEFT) throw new Trouble(noRoom(0));
                }
            }
        }
    }

    // ---- into the msu folder ----------------------------------------------------------------------------

    private static String keepPack(Map<String, Folder> found) throws Exception {
        Folder best = null;
        for (Folder f : found.values())
            if (f.tracks > 0 && (best == null || f.tracks > best.tracks)) best = f;
        if (best == null)
            throw new Trouble(patches(found) > 0
                    ? "That's only the patch. Add the pack with its music tracks (.pcm) first; you'll then be asked for "
                      + "the patch."
                    : "There are no music tracks in it (.pcm files with a number, like name-1.pcm).");
        if (best.patches == 0) {
            Folder p = nearestPatches(found);
            if (p != null) movePatches(p.dir, best.dir);
        }
        final String base = packName(best.source);
        String name = base;
        for (int k = 2; new File(msuDir, name).exists(); k++) name = base + " (" + k + ")";
        if (stop) throw new Trouble("");
        if (!best.dir.renameTo(new File(msuDir, name))) throw new IOException("not moved");
        return name;
    }

    private static String keepPatch(Map<String, Folder> found) throws Exception {
        Folder p = nearestPatches(found);
        if (p == null) throw new Trouble("There's no MSU-1 patch (.bps or .ips) in it.");
        final File pack = new File(msuDir, patchFor);
        if (!pack.isDirectory()) throw new Trouble("The music pack isn't there any more.");
        // (a patch that was there didn't do: set aside, not deleted)
        final File[] old = pack.listFiles();
        if (old != null)
            for (File f : old)
                if (isPatch(f.getName())) {
                    final File aside = new File(pack, f.getName() + ".old");
                    aside.delete();
                    f.renameTo(aside);
                }
        movePatches(p.dir, pack);
        return patchFor;
    }

    /** The patches nearest the top (a patch's zip can hold others in folders: other languages, other games). */
    private static Folder nearestPatches(Map<String, Folder> found) {
        Folder best = null;
        for (Folder f : found.values())
            if (f.patches > 0 && (best == null || f.depth < best.depth)) best = f;
        return best;
    }

    private static void movePatches(File from, File to) throws IOException {
        final File[] files = from.listFiles();
        if (files == null) return;
        for (File f : files)
            if (isPatch(f.getName()) && !f.renameTo(new File(to, f.getName()))) throw new IOException("not moved");
    }

    // ---- odds and ends ----------------------------------------------------------------------------------

    private static int tracks(Map<String, Folder> found) {
        int n = 0;
        for (Folder f : found.values()) n += f.tracks;
        return n;
    }

    private static int patches(Map<String, Folder> found) {
        int n = 0;
        for (Folder f : found.values()) n += f.patches;
        return n;
    }

    private static boolean isPatch(String n) {
        n = n.toLowerCase(Locale.ROOT);
        return !n.startsWith(".") && (n.endsWith(".bps") || n.endsWith(".ips"));
    }

    /** NAME-N.pcm */
    private static boolean isTrack(String n) {
        if (n.startsWith(".") || !n.toLowerCase(Locale.ROOT).endsWith(".pcm")) return false;
        final int dash = n.lastIndexOf('-'), end = n.length() - 4;
        if (dash < 1 || dash + 1 >= end) return false;
        for (int i = dash + 1; i < end; i++) if (n.charAt(i) < '0' || n.charAt(i) > '9') return false;
        return true;
    }

    private static int depth(String dir) {
        if (dir.isEmpty()) return 0;
        int n = 1;
        for (int i = 0; i < dir.length(); i++) if (dir.charAt(i) == '/') n++;
        return n;
    }

    private static String cut(String n) {
        return n.toLowerCase(Locale.ROOT).endsWith(".zip") ? n.substring(0, n.length() - 4) : n;
    }

    /** A name that is safe as a file's. */
    private static String plain(String n) {
        StringBuilder b = new StringBuilder();
        for (int i = 0; i < n.length(); i++) {
            final char c = n.charAt(i);
            b.append(c < 32 || c == 127 || "/\\:*?\"<>|".indexOf(c) >= 0 || Character.isSurrogate(c) ? '_' : c);
        }
        return b.toString();
    }

    /** ... and as a pack's: it's shown in the menu and kept in the settings file. */
    private static String packName(String n) {
        n = plain(n).trim();
        while (n.startsWith(".")) n = n.substring(1).trim();
        if (n.length() > 60) n = n.substring(0, 60).trim();
        while (n.endsWith(".")) n = n.substring(0, n.length() - 1).trim();
        return n.isEmpty() ? "Music Pack" : n;
    }

    private static String noRoom(long need) {
        final long mb = 1L << 20, free = Math.max(0, msuDir.getUsableSpace() - ROOM_LEFT) / mb;
        return "There isn't enough free space on this device" + (need > 0 ? ": it needs " + (need / mb + 1) + " MB and "
                + free + " MB can be used." : " for this pack.");
    }

    private static String name(ContentResolver cr, Uri u) {
        try (Cursor c = cr.query(u, new String[] { OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            if (c != null && c.moveToFirst() && c.getString(0) != null) return c.getString(0);
        } catch (Exception e) {
            // (a name is made up below)
        }
        return "Music Pack";
    }

    private static long size(ContentResolver cr, Uri u) {
        try (Cursor c = cr.query(u, new String[] { OpenableColumns.SIZE }, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) return c.getLong(0);
        } catch (Exception e) {
            // (unknown)
        }
        return 0;
    }

    /** Only ever called on msu/.adding, which this class made. */
    private static void wipe(File f) {
        final File[] in = f.listFiles();
        if (in != null) for (File k : in) wipe(k);
        f.delete();
    }

    /** Counts what is read, for the progress shown. */
    private static final class Counted extends FilterInputStream {
        Counted(InputStream in) { super(in); }

        @Override
        public int read() throws IOException {
            int r = in.read();
            if (r >= 0) done++;
            return r;
        }

        @Override
        public int read(byte[] b, int off, int len) throws IOException {
            int r = in.read(b, off, len);
            if (r > 0) done += r;
            return r;
        }
    }
}
