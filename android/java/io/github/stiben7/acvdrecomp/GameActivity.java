package io.github.stiben7.acvdrecomp;

import android.app.AlertDialog;
import android.app.NativeActivity;
import android.os.Bundle;
import android.text.InputFilter;
import android.text.InputType;
import android.view.View;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.widget.EditText;

/** NativeActivity plus the one thing native code cannot do well: text entry with the Android keyboard. */
public class GameActivity extends NativeActivity {
    static { System.loadLibrary("acvd"); }
    static native void nativeText(boolean cancelled, String text);

    private AlertDialog dialog;

    @Override protected void onCreate(Bundle b) {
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
