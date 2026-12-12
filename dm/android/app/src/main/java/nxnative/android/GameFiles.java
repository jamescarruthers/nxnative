package nxnative.android;

import android.content.Context;
import android.content.pm.ApplicationInfo;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Where the game's files are and the host's command line and environment (README.md, "Game files"). The game folder is the player's own, never in the APK:
 * <pre>
 *   game/dm/                 the host's modules folder (the host's first argument): the rewritten modules and their tables, from the NSP script
 *   game/romfs.img | romfs/  the RomFS (DM_ROMFS)
 *   game/control.nacp, html/, romfs_programs/   beside the RomFS, where the host finds them without a variable, if the game has them
 *   game/aoc/                add-on content, if any (DM_AOC_DIR)
 *   game/shaders/            the shader libraries (DM_MSL_DIR; the Vulkan replay reads v-&lt;DMSH_CHAIN&gt;-&lt;DMSH_VK_CHAIN&gt;/ under it)
 *   game/font/               the shared-font stand-ins (DM_FONT_DIR)
 *   game/env.txt             optional DM_* settings, one KEY=VALUE per line ('#' starts a comment)
 * </pre>
 * The folder is looked for in the app's internal storage (files/game, where "Import a game folder" copies it) and then in its external storage
 * (Android/data/&lt;application ID&gt;/files/game, which adb push and a computer's file transfer reach). Saves and temporary files stay internal; the log and the album are external,
 * so the player can fetch them.
 */
final class GameFiles {
    final Context ctx;
    final File internal, external;

    GameFiles(Context c) {
        ctx = c;
        internal = c.getFilesDir();
        File e = c.getExternalFilesDir(null);
        external = e != null ? e : internal;
    }

    File importTarget() { return new File(internal, "game"); }
    File log() { return new File(external, "log.txt"); }

    /** The game folder in use: the first of the two with a modules folder, else null. */
    File gameDir() {
        for (File d : new File[] { new File(internal, "game"), new File(external, "game") })
            if (new File(d, "dm").isDirectory()) return d;
        return null;
    }

    static File romfs(File game) {
        File[] all = game.listFiles();
        if (all != null) for (File f : all) if (f.isFile() && f.getName().equalsIgnoreCase("romfs.img")) return f;   // any letter case, as the iOS app takes it
        File d = new File(game, "romfs");
        return d.isDirectory() ? d : null;
    }

    /** What is missing for Play, or null when the folder is complete. */
    String problem() {
        File g = gameDir();
        if (g == null) return "No game folder. Copy one to " + new File(external, "game") + " (adb push, or a computer's file transfer), or import one.";
        if (romfs(g) == null) return "The game folder " + g + " has no romfs.img or romfs folder.";
        return null;
    }

    String hostPath() {
        ApplicationInfo ai = ctx.getApplicationInfo();
        return new File(ai.nativeLibraryDir, "libdmhost.so").getPath();
    }

    String[] args() {
        return new String[] { "dmhost", new File(gameDir(), "dm").getPath() };
    }

    /** The host's environment: the folders, then the game folder's env.txt (its DM_* lines win). */
    String[] env() {
        File g = gameDir();
        Map<String, String> e = new LinkedHashMap<>();
        e.put("DM_SAVE", mkdirs(new File(internal, "save")));
        e.put("DM_TEMP", mkdirs(new File(internal, "temp")));
        e.put("DM_SDCARD", new File(internal, "sdmc").getPath());
        e.put("DM_SYSTEM_DIR", new File(internal, "system").getPath());
        e.put("DM_GUEST_FILE_DIR", ctx.getCacheDir().getPath());
        e.put("DM_ALBUM_DIR", new File(external, "album").getPath());
        e.put("DM_ROMFS", romfs(g).getPath());
        if (new File(g, "aoc").isDirectory()) e.put("DM_AOC_DIR", new File(g, "aoc").getPath());
        if (new File(g, "shaders").isDirectory()) e.put("DM_MSL_DIR", new File(g, "shaders").getPath());
        if (new File(g, "font").isDirectory()) e.put("DM_FONT_DIR", new File(g, "font").getPath());
        for (String[] kv : envFile(new File(g, "env.txt"))) e.put(kv[0], kv[1]);
        List<String> out = new ArrayList<>();
        for (Map.Entry<String, String> x : e.entrySet()) out.add(x.getKey() + "=" + x.getValue());
        return out.toArray(new String[0]);
    }

    private static String mkdirs(File d) {
        if (!d.isDirectory() && !d.mkdirs()) android.util.Log.e("dmapp", "cannot make " + d);
        return d.getPath();
    }

    private static List<String[]> envFile(File f) {
        List<String[]> out = new ArrayList<>();
        if (!f.isFile()) return out;
        try (BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream(f), StandardCharsets.UTF_8))) {
            for (String l; (l = r.readLine()) != null; ) {
                l = l.trim();
                int eq = l.indexOf('=');
                if (l.startsWith("#") || eq <= 0 || !l.startsWith("DM_")) continue;   // only the host's own switches
                out.add(new String[] { l.substring(0, eq).trim(), l.substring(eq + 1).trim() });
            }
        } catch (java.io.IOException ex) {
            android.util.Log.e("dmapp", "env.txt: " + ex);
        }
        return out;
    }

    /** log.txt becomes log.prev.txt, as on the iPhone. */
    void rotateLog() {
        File log = log(), prev = new File(external, "log.prev.txt");
        if (prev.exists() && !prev.delete()) android.util.Log.w("dmapp", "cannot remove " + prev);
        if (log.exists() && !log.renameTo(prev)) android.util.Log.w("dmapp", "cannot rename " + log);
    }
}
