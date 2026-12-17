package io.github.stiben7.acvdrecomp;

import android.app.AlertDialog;
import android.app.NativeActivity;
import android.os.Bundle;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.text.InputFilter;
import android.text.InputType;
import android.view.View;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.widget.EditText;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import org.json.JSONException;
import org.json.JSONObject;

/** NativeActivity plus the one thing native code cannot do well: text entry with the Android keyboard. */
public class GameActivity extends NativeActivity {
    static { System.loadLibrary("acvd"); }
    static native void nativeText(boolean cancelled, String text);

    private AlertDialog dialog;

    @Override protected void onCreate(Bundle b) {
        addDriver();   // before super: it starts the native code
        super.onCreate(b);
        hideBars();
    }

    @Override public void onWindowFocusChanged(boolean focus) {
        super.onWindowFocusChanged(focus);
        if (focus) hideBars();
    }

    private void hideBars() {
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN
            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }

    /*
     * A driver package (.adpkg.zip, such as Turnip) saved as driver.zip next to EBOOT.elf replaces the system's Vulkan
     * driver. Drivers can only be opened from internal storage, so it is unpacked there first.
     */
    private void addDriver() {
        File data = null;
        File[] all = getExternalFilesDirs(null);
        for (int k = all.length - 1; k >= 0 && data == null; k--)
            if (all[k] != null && new File(all[k], "EBOOT.elf").isFile()) data = all[k];
        if (data == null) return;
        File zip = new File(data, "driver.zip"), dir = new File(getFilesDir(), "driver");
        if (!zip.isFile()) return;
        try {
            String id = zip.length() + " " + zip.lastModified();
            File done = new File(dir, "unpacked");
            if (!done.isFile() || !id.equals(new String(Files.readAllBytes(done.toPath())))) {
                dir.mkdirs();
                try (ZipInputStream z = new ZipInputStream(new FileInputStream(zip))) {
                    for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                        if (e.isDirectory()) continue;
                        File out = new File(dir, new File(e.getName()).getName());   // the package is flat: no paths
                        Files.copy(z, out.toPath(), StandardCopyOption.REPLACE_EXISTING);
                    }
                }
                Files.write(done.toPath(), id.getBytes());
            }
            JSONObject meta = new JSONObject(new String(Files.readAllBytes(new File(dir, "meta.json").toPath())));
            Os.setenv("ACVD_DRIVER_DIR", dir.getPath(), true);
            Os.setenv("ACVD_DRIVER_NAME", meta.getString("libraryName"), true);
            Log.i("acvd", "driver: " + meta.optString("name"));
        } catch (IOException | JSONException | ErrnoException e) {
            Log.e("acvd", "driver.zip can't be used", e);
        }
    }

    // called from native code on any thread
    public void openKeyboard(final String title, final String init, final int limit) {
        runOnUiThread(() -> {
            closeNow();
            final EditText e = new EditText(this);
            e.setSingleLine(true);
            e.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
            e.setImeOptions(EditorInfo.IME_ACTION_DONE | EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_FLAG_NO_FULLSCREEN);
            if (limit > 0) e.setFilters(new InputFilter[] {new InputFilter.LengthFilter(limit)});
            e.setText(init);
            e.setSelection(e.length());
            final boolean[] sent = {false};
            final AlertDialog d = new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle(title).setView(e)
                .setPositiveButton(android.R.string.ok, (x, w) -> { sent[0] = true; nativeText(false, e.getText().toString()); })
                .setNegativeButton(android.R.string.cancel, null)
                .create();
            d.setCanceledOnTouchOutside(false);
            d.setOnDismissListener(x -> { dialog = null; if (!sent[0]) { sent[0] = true; nativeText(true, ""); } });
            e.setOnEditorActionListener((v, a, k) -> {
                if (sent[0]) return true;
                sent[0] = true;
                nativeText(false, e.getText().toString());
                d.dismiss();
                return true;
            });
            d.getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_VISIBLE);
            dialog = d;
            d.show();
            e.requestFocus();
        });
    }

    public void closeKeyboard() { runOnUiThread(this::closeNow); }

    private void closeNow() { if (dialog != null) dialog.dismiss(); }
}
