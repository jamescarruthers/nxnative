package nxnative.android;

import android.annotation.SuppressLint;
import android.app.Activity;
import android.content.ContentResolver;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.view.Gravity;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/**
 * The first screen: where the game folder is, Play, "Import a game folder", which copies a folder the player picks (Storage Access Framework) into the app's internal storage,
 * the last log, and the open-source licences (LicencesActivity).
 * A copy and not the folder itself: the host opens its files by path and maps them, which a document URI does not allow (README.md, "Game files").
 */
public final class LauncherActivity extends Activity {
    private static final int PICK_FOLDER = 1;
    private TextView status, logView;
    private Button play, importButton;
    private GameFiles files;
    private volatile boolean importing;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        files = new GameFiles(this);
        int pad = (int) (16 * getResources().getDisplayMetrics().density);
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(pad, pad, pad, pad);
        status = new TextView(this);
        status.setTextIsSelectable(true);
        play = new Button(this);
        play.setText(R.string.play);
        play.setOnClickListener(v -> startActivity(new Intent(this, GameActivity.class)));
        importButton = new Button(this);
        importButton.setText(R.string.import_folder);
        importButton.setOnClickListener(v -> startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), PICK_FOLDER));
        Button licences = new Button(this);
        licences.setText(R.string.licences);
        licences.setOnClickListener(v -> startActivity(new Intent(this, LicencesActivity.class)));
        Button showLog = new Button(this);
        showLog.setText(R.string.open_log);
        logView = new TextView(this);
        logView.setTextIsSelectable(true);
        logView.setTypeface(android.graphics.Typeface.MONOSPACE);
        showLog.setOnClickListener(v -> logView.setText(tail(files.log(), 200)));
        col.addView(status);
        col.addView(play);
        col.addView(importButton);
        col.addView(showLog);
        col.addView(licences);
        col.addView(logView);
        col.setGravity(Gravity.TOP);
        ScrollView sv = new ScrollView(this);
        sv.addView(col);
        setContentView(sv);
    }

    @Override
    protected void onResume() {
        super.onResume();
        refresh();
    }

    @SuppressLint("SetTextI18n")   // English only, as the rest of the project
    private void refresh() {
        if (importing) return;
        String p = files.problem();
        String transport = NativeHost.transport() == 0 ? "host process" : "host in the app's process";
        status.setText((p != null ? p : "Game folder: " + files.gameDir()) + "\n\nLog: " + files.log() + "\nBuild: " + BuildConfig.GAME_ID + ", " + transport
                + (NativeHost.running() ? "\nThe game is running." : ""));
        play.setEnabled(p == null || NativeHost.running());
        importButton.setEnabled(!NativeHost.running());
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != PICK_FOLDER || result != RESULT_OK || data == null || data.getData() == null) return;
        Uri tree = data.getData();
        importing = true;
        play.setEnabled(false);
        importButton.setEnabled(false);
        new Thread(() -> {
            String msg;
            File target = files.importTarget(), staging = new File(target.getPath() + ".partial");
            try {
                deleteTree(staging);
                long[] count = new long[2];
                copyTree(getContentResolver(), tree, DocumentsContract.getTreeDocumentId(tree), staging, count);
                deleteTree(target);
                if (!staging.renameTo(target)) throw new IOException("cannot rename " + staging + " to " + target);
                msg = "Imported " + count[0] + " files (" + (count[1] >> 20) + " MiB).";
            } catch (IOException | RuntimeException e) {
                msg = "Import failed: " + e.getMessage();
            }
            String m = msg;
            runOnUiThread(() -> { importing = false; refresh(); status.append("\n\n" + m); });
        }, "import").start();
    }

    private void progress(String s) { runOnUiThread(() -> status.setText(s)); }

    // A folder of the document tree, copied file by file into dir
    private void copyTree(ContentResolver cr, Uri tree, String docId, File dir, long[] count) throws IOException {
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("cannot make " + dir);
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, docId);
        String[] cols = { DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE };
        try (Cursor c = cr.query(children, cols, null, null, null)) {
            if (c == null) throw new IOException("cannot list " + docId);
            byte[] buf = new byte[1 << 20];
            while (c.moveToNext()) {
                String id = c.getString(0), name = c.getString(1), mime = c.getString(2);
                if (name == null || name.contains("/") || name.equals("..") || name.equals(".")) continue;
                File out = new File(dir, name);
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(mime)) { copyTree(cr, tree, id, out, count); continue; }
                try (InputStream in = cr.openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, id)); OutputStream os = new FileOutputStream(out)) {
                    if (in == null) throw new IOException("cannot open " + name);
                    for (int n; (n = in.read(buf)) > 0; ) {
                        os.write(buf, 0, n);
                        count[1] += n;
                    }
                }
                count[0]++;
                if (count[0] % 50 == 0) progress("Importing: " + count[0] + " files, " + (count[1] >> 20) + " MiB…");
            }
        }
    }

    private static void deleteTree(File f) throws IOException {
        File[] kids = f.listFiles();
        if (kids != null) for (File k : kids) deleteTree(k);
        if (f.exists() && !f.delete()) throw new IOException("cannot delete " + f);
    }

    private static String tail(File f, int lines) {
        if (!f.isFile()) return "(no log yet)";
        java.util.ArrayDeque<String> q = new java.util.ArrayDeque<>();
        try (BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream(f), StandardCharsets.UTF_8))) {
            for (String l; (l = r.readLine()) != null; ) { q.add(l); if (q.size() > lines) q.poll(); }
        } catch (IOException e) {
            return e.toString();
        }
        return String.join("\n", q);
    }
}
