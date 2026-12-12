package nxnative.android;

import android.app.Activity;
import android.graphics.Typeface;
import android.os.Bundle;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;

/**
 * The open-source licences of the app's native code: assets/THIRD_PARTY_NOTICES.txt, which the build writes from notices/notices.tsv and the licence files it names
 * (README.md, "Licence notices"), shown whole in a selectable monospace text that scrolls.
 */
public final class LicencesActivity extends Activity {
    static final String ASSET = "THIRD_PARTY_NOTICES.txt";

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        setTitle(R.string.licences);
        int pad = (int) (16 * getResources().getDisplayMetrics().density);
        TextView text = new TextView(this);
        text.setTextIsSelectable(true);
        text.setTypeface(Typeface.MONOSPACE);
        text.setPadding(pad, pad, pad, pad);
        try {
            text.setText(read());
        } catch (IOException e) {
            text.setText(getString(R.string.licences_missing, e.toString()));
        }
        ScrollView sv = new ScrollView(this);
        sv.addView(text);
        setContentView(sv);
    }

    private String read() throws IOException {
        try (InputStream in = getAssets().open(ASSET)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[1 << 16];
            for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
            return out.toString(StandardCharsets.UTF_8.name());
        }
    }
}
