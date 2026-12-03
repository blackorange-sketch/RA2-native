package org.ra2native;

import android.app.NativeActivity;
import android.content.Context;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.EditText;
import android.widget.FrameLayout;

// NativeActivity cannot show a soft keyboard on its own (its view is not a text editor), so a tiny invisible EditText provides the
// input connection and forwards every typed character / key to the native side.
public class MainActivity extends NativeActivity {
    static volatile boolean running;   // the game runs in this process (the launcher then just brings it back)
    private EditText edit;

    @Override
    protected void onCreate(android.os.Bundle b) {
        running = true;
        super.onCreate(b);
        hidePointer();
        // Wi-Fi drops broadcast/multicast packets unless a multicast lock is held: LAN games find each other by broadcast
        try {
            android.net.wifi.WifiManager wm = (android.net.wifi.WifiManager) getApplicationContext().getSystemService(WIFI_SERVICE);
            if (wm != null) {
                multicastLock = wm.createMulticastLock("ra2-lan");
                multicastLock.setReferenceCounted(false);
                multicastLock.acquire();
            }
        } catch (Exception ignored) {}
    }
    // the game draws its own cursor (the game's cursors, like on the PC): no system mouse arrow on top of it. The decor view's
    // pointer icon applies wherever its children do not set their own.
    private void hidePointer() {
        try {
            android.view.PointerIcon none = android.view.PointerIcon.getSystemIcon(this, android.view.PointerIcon.TYPE_NULL);
            View d = getWindow().getDecorView();
            d.setPointerIcon(none);
            setPointerIconAll(d, none);
        } catch (Exception ignored) {}
    }
    private static void setPointerIconAll(View v, android.view.PointerIcon icon) {
        v.setPointerIcon(icon);
        if (v instanceof ViewGroup) for (int i = 0; i < ((ViewGroup) v).getChildCount(); i++) setPointerIconAll(((ViewGroup) v).getChildAt(i), icon);
    }
    @Override
    public void onWindowFocusChanged(boolean has) {
        super.onWindowFocusChanged(has);
        if (has) hidePointer();   // (views added later: the keyboard's text field)
    }
    private android.net.wifi.WifiManager.MulticastLock multicastLock;
    private boolean shown;

    // registered from native code (RegisterNatives)
    public static native void nativeChar(int codeUnit);
    public static native void nativeKey(int androidKey, boolean down);

    // haptic feedback (native code, platform thread): 1 a tick (button, tap), 2 a click (selection box), 3 heavy (group set)
    Vibrator vib;
    public void buzz(int kind) {
        try {
            if (vib == null) vib = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
            if (vib == null || !vib.hasVibrator()) return;
            int e = kind >= 3 ? VibrationEffect.EFFECT_HEAVY_CLICK : kind == 2 ? VibrationEffect.EFFECT_CLICK : VibrationEffect.EFFECT_TICK;
            vib.vibrate(VibrationEffect.createPredefined(e));
        } catch (Exception ignored) {}
    }

    public void toggleKeyboard() {
        runOnUiThread(new Runnable() {
            public void run() {
                InputMethodManager imm = (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
                if (edit == null) {
                    edit = new EditText(MainActivity.this);
                    edit.setAlpha(0.01f);
                    edit.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS | InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD);
                    edit.setImeOptions(EditorInfo.IME_ACTION_DONE | EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_FLAG_NO_FULLSCREEN);
                    edit.addTextChangedListener(new TextWatcher() {
                        public void beforeTextChanged(CharSequence s, int a, int b, int c) {}
                        public void onTextChanged(CharSequence s, int start, int before, int count) {
                            for (int i = start; i < start + count && i < s.length(); i++) nativeChar(s.charAt(i));
                        }
                        public void afterTextChanged(Editable e) { if (e.length() > 0) e.clear(); }
                    });
                    edit.setOnKeyListener(new View.OnKeyListener() {
                        public boolean onKey(View v, int keyCode, KeyEvent ev) {
                            if (keyCode == KeyEvent.KEYCODE_BACK) return false;
                            // volume keys belong to the system
                            if (keyCode == KeyEvent.KEYCODE_VOLUME_UP || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN || keyCode == KeyEvent.KEYCODE_VOLUME_MUTE) return false;
                            if (ev.getAction() == KeyEvent.ACTION_DOWN || ev.getAction() == KeyEvent.ACTION_UP) nativeKey(keyCode, ev.getAction() == KeyEvent.ACTION_DOWN);
                            return true;
                        }
                    });
                    edit.setOnEditorActionListener(new android.widget.TextView.OnEditorActionListener() {
                        public boolean onEditorAction(android.widget.TextView v, int actionId, KeyEvent ev) {
                            nativeKey(KeyEvent.KEYCODE_ENTER, true);
                            nativeKey(KeyEvent.KEYCODE_ENTER, false);
                            return true;
                        }
                    });
                    addContentView(edit, new FrameLayout.LayoutParams(8, 8));
                }
                if (!shown) {
                    edit.setVisibility(View.VISIBLE);
                    edit.requestFocus();
                    imm.showSoftInput(edit, InputMethodManager.SHOW_FORCED);
                    shown = true;
                } else {
                    imm.hideSoftInputFromWindow(edit.getWindowToken(), 0);
                    edit.clearFocus();
                    edit.setVisibility(View.GONE);   // otherwise it keeps the focus and swallows hardware keys
                    shown = false;
                }
            }
        });
    }
}
