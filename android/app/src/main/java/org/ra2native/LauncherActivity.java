package org.ra2native;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

// The app's single entry: pick Red Alert 2 or Yuri's Revenge, the game folder and the settings, then start the game.
// Each game runs as its own native activity in its own process (MainActivity: Yuri's Revenge, Ra2Activity: Red Alert 2).
// The choices are handed over in the files the native side reads (in getFilesDir()):
//   gamepath_<tag>.txt  full path of the game's exe        language_<tag>.txt  language pack folder name ("" = original)
//   settings_<tag>.txt  "res=N filter=N"                  autostart_<tag>     present: start without the native start screen
public class LauncherActivity extends Activity {
    static final String[] TAG = {"game", "gamemd"};
    static final String[] EXE = {"game.exe", "gamemd.exe"};
    static final String[] TITLE = {"RED ALERT 2", "YURI'S REVENGE"};
    static final String[] SUB = {"Command & Conquer · 1.006", "Red Alert 2 expansion · 1.001"};
    static final int[][] GRAD = {{0xFF8E1414, 0xFF3A0607}, {0xFF5B2A86, 0xFF1E0B33}};
    static final int[] ACCENT = {0xFFE53935, 0xFFB388FF};
    static final String[] RES = {"600", "720", "768", "900", "×2"};
    static final String[] RES_HINT = {"largest units", "", "", "smallest units", "half the screen, crispest"};
    static final String[] FILTER = {"Smooth", "Sharp", "HQ", "FSR"};
    static final int REQ_FOLDER = 7;

    int game = 1;                       // selected: 0 Red Alert 2, 1 Yuri's Revenge
    String folder;                      // the game folder (holds game.exe and/or gamemd.exe)
    int[] res = {1, 1}, filter = {1, 1};
    String[] lang = {"", ""};
    boolean logOn = true;               // the log file on the shared storage (/sdcard/ra2_native*.log)
    boolean wideOn = true;              // menus over the whole width of the screen
    boolean hapticOn = true;            // vibration on taps and buttons
    LinearLayout root, settings;
    View[] cards = new View[2];
    TextView[] cardStatus = new TextView[2];
    TextView folderText, warn;

    float dp(float v) { return TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()); }
    int px(float v) { return Math.round(dp(v)); }

    static GradientDrawable round(int color, float radius, int stroke, int strokeColor) {
        GradientDrawable g = new GradientDrawable();
        g.setColor(color);
        g.setCornerRadius(radius);
        if (stroke > 0) g.setStroke(stroke, strokeColor);
        return g;
    }

    TextView text(String s, float sp, int color, boolean bold) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        if (bold) t.setTypeface(Typeface.create("sans-serif-condensed", Typeface.BOLD));
        return t;
    }

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN);
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN);
        load();
        build();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (folder == null || !new File(folder).isDirectory()) folder = findFolder();
        refresh();
    }

    // ---- saved choices
    File f(String name) { return new File(getFilesDir(), name); }
    static String read(File file) {
        try { return new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8).trim(); } catch (Exception e) { return null; }
    }
    static void write(File file, String s) {
        try (FileOutputStream o = new FileOutputStream(file)) { o.write(s.getBytes(StandardCharsets.UTF_8)); } catch (Exception ignored) {}
    }
    void load() {
        logOn = !"0".equals(read(f("logging.txt")));
        wideOn = !"0".equals(read(f("widemenu.txt")));
        hapticOn = !"0".equals(read(f("haptics.txt")));
        String g = read(f("launcher_game.txt"));
        if ("0".equals(g)) game = 0;
        for (int i = 0; i < 2; i++) {
            String p = read(f("gamepath_" + TAG[i] + ".txt"));
            if (p != null && folder == null && new File(p).exists()) folder = new File(p).getParent();
            String l = read(f("language_" + TAG[i] + ".txt"));
            if (l != null) lang[i] = l;
            String s = read(f("settings_" + TAG[i] + ".txt"));
            if (s != null) {
                try {
                    for (String part : s.split("\\s+")) {
                        if (part.startsWith("res=")) res[i] = Math.max(0, Math.min(4, Integer.parseInt(part.substring(4))));
                        if (part.startsWith("filter=")) filter[i] = Math.max(0, Math.min(3, Integer.parseInt(part.substring(7))));
                    }
                } catch (Exception ignored) {}
            }
        }
    }
    void save() {
        write(f("launcher_game.txt"), String.valueOf(game));
        write(f("logging.txt"), logOn ? "1" : "0");
        write(f("widemenu.txt"), wideOn ? "1" : "0");
        write(f("haptics.txt"), hapticOn ? "1" : "0");
        for (int i = 0; i < 2; i++) {
            write(f("language_" + TAG[i] + ".txt"), lang[i]);
            write(f("settings_" + TAG[i] + ".txt"), "res=" + res[i] + " filter=" + filter[i] + "\n");
        }
    }

    // ---- the game folder
    static File exeIn(String dir, String exe) {
        if (dir == null) return null;
        File[] fs = new File(dir).listFiles();
        if (fs != null) for (File x : fs) if (x.getName().equalsIgnoreCase(exe)) return x;
        return null;
    }
    // looks for a folder with gamemd.exe or game.exe up to three levels below the shared storage
    String findFolder() {
        if (!hasAccess()) return null;
        List<File> q = new ArrayList<>(Arrays.asList(Environment.getExternalStorageDirectory()));
        List<Integer> depth = new ArrayList<>(Arrays.asList(0));
        for (int i = 0; i < q.size() && i < 20000; i++) {
            File[] fs = q.get(i).listFiles();
            if (fs == null) continue;
            for (File x : fs) {
                String n = x.getName().toLowerCase();
                if (n.equals("gamemd.exe") || n.equals("game.exe")) return q.get(i).getPath();
                if (x.isDirectory() && depth.get(i) < 3 && !n.startsWith(".") && !n.equals("android")) { q.add(x); depth.add(depth.get(i) + 1); }
            }
        }
        return null;
    }
    boolean hasAccess() { return Build.VERSION.SDK_INT < 30 || Environment.isExternalStorageManager(); }
    List<String> languages() {
        List<String> out = new ArrayList<>();
        if (folder == null) return out;
        File[] fs = new File(folder).listFiles();
        if (fs != null) for (File x : fs)
            if (x.isDirectory() && x.getName().equalsIgnoreCase("languages")) {
                File[] ls = x.listFiles();
                if (ls != null) for (File l : ls) if (l.isDirectory() && !l.getName().startsWith(".")) out.add(l.getName());
            }
        java.util.Collections.sort(out);
        return out;
    }

    // ---- the screen
    void build() {
        FrameLayout bg = new FrameLayout(this);
        GradientDrawable g = new GradientDrawable(GradientDrawable.Orientation.TL_BR, new int[]{0xFF07090D, 0xFF10141C, 0xFF180A0C});
        bg.setBackground(g);
        ScrollView sv = new ScrollView(this);
        sv.setFillViewport(true);
        bg.addView(sv);
        root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(px(28), px(18), px(28), px(18));
        sv.addView(root);

        // header
        LinearLayout head = new LinearLayout(this);
        head.setGravity(Gravity.CENTER_VERTICAL);
        TextView t = text("RA2 NATIVE", 30, Color.WHITE, true);
        t.setLetterSpacing(0.25f);
        head.addView(t);
        String ver = "";
        try { ver = getPackageManager().getPackageInfo(getPackageName(), 0).versionName; } catch (Exception ignored) {}
        TextView v = text("  " + ver, 12, 0xFF6B7280, false);
        head.addView(v);
        root.addView(head);
        TextView sub = text("Command & Conquer Red Alert 2 · Yuri's Revenge — natively on Android", 13, 0xFF9CA3AF, false);
        root.addView(sub);

        warn = text("", 14, 0xFFFFC107, true);
        warn.setPadding(px(14), px(10), px(14), px(10));
        warn.setBackground(round(0x33FFC107, dp(10), px(1), 0x66FFC107));
        LinearLayout.LayoutParams wl = new LinearLayout.LayoutParams(-1, -2);
        wl.topMargin = px(12);
        root.addView(warn, wl);
        warn.setOnClickListener(x -> {
            if (!hasAccess()) {
                try { startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:" + getPackageName()))); }
                catch (Exception e) { startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION)); }
            } else pickFolder();
        });

        // body: the two games on the left, the settings on the right
        LinearLayout body = new LinearLayout(this);
        body.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams bl = new LinearLayout.LayoutParams(-1, -2);
        bl.topMargin = px(14);
        root.addView(body, bl);

        LinearLayout gamesCol = new LinearLayout(this);
        gamesCol.setOrientation(LinearLayout.VERTICAL);
        body.addView(gamesCol, new LinearLayout.LayoutParams(0, -2, 1.1f));
        for (int i = 1; i >= 0; i--) gamesCol.addView(card(i));

        settings = new LinearLayout(this);
        settings.setOrientation(LinearLayout.VERTICAL);
        settings.setPadding(px(18), px(14), px(18), px(16));
        settings.setBackground(round(0xCC111827, dp(16), px(1), 0x22FFFFFF));
        LinearLayout.LayoutParams sl = new LinearLayout.LayoutParams(0, -2, 1f);
        sl.leftMargin = px(18);
        body.addView(settings, sl);
        setContentView(bg);
    }

    View card(int i) {
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.HORIZONTAL);
        c.setGravity(Gravity.CENTER_VERTICAL);
        c.setPadding(px(20), px(16), px(16), px(16));
        LinearLayout.LayoutParams cl = new LinearLayout.LayoutParams(-1, -2);
        cl.bottomMargin = px(12);
        c.setLayoutParams(cl);
        LinearLayout txt = new LinearLayout(this);
        txt.setOrientation(LinearLayout.VERTICAL);
        TextView name = text(TITLE[i], 24, Color.WHITE, true);
        name.setLetterSpacing(0.08f);
        txt.addView(name);
        txt.addView(text(SUB[i], 12, 0xCCFFFFFF, false));
        cardStatus[i] = text("", 12, 0xFFFFFFFF, true);
        cardStatus[i].setPadding(0, px(6), 0, 0);
        txt.addView(cardStatus[i]);
        c.addView(txt, new LinearLayout.LayoutParams(0, -2, 1f));
        TextView play = text("PLAY", 18, Color.WHITE, true);
        play.setLetterSpacing(0.2f);
        play.setGravity(Gravity.CENTER);
        play.setPadding(px(22), px(12), px(22), px(12));
        play.setBackground(round(0x33FFFFFF, dp(26), px(2), 0xCCFFFFFF));
        play.setOnClickListener(x -> { game = i; refresh(); start(); });
        c.addView(play);
        c.setOnClickListener(x -> { game = i; refresh(); });
        cards[i] = c;
        return c;
    }

    void refresh() {
        boolean access = hasAccess();
        if (!access) warn.setText("Allow \"All files access\" so the games can read their files — tap here");
        else if (folder == null) warn.setText("Game folder not found. Copy the Red Alert 2 folder (game.exe, gamemd.exe, .mix files) to the phone, then tap here to choose it");
        warn.setVisibility(!access || folder == null ? View.VISIBLE : View.GONE);
        for (int i = 0; i < 2; i++) {
            GradientDrawable g = new GradientDrawable(GradientDrawable.Orientation.LEFT_RIGHT, GRAD[i]);
            g.setCornerRadius(dp(18));
            if (i == game) g.setStroke(px(3), ACCENT[i]); else g.setStroke(px(1), 0x33FFFFFF);
            cards[i].setBackground(g);
            cards[i].setAlpha(i == game ? 1f : 0.72f);
            File exe = exeIn(folder, EXE[i]);
            cardStatus[i].setText(exe != null ? "● Ready" : "○ " + EXE[i] + " is missing in the game folder");
            cardStatus[i].setTextColor(exe != null ? 0xFF86EFAC : 0xFFFCA5A5);
        }
        buildSettings();
    }

    void buildSettings() {
        settings.removeAllViews();
        TextView h = text(TITLE[game] + " · SETTINGS", 13, ACCENT[game], true);
        h.setLetterSpacing(0.15f);
        settings.addView(h);
        List<String> ls = languages();
        List<String> langOpts = new ArrayList<>();
        langOpts.add("Original");
        langOpts.addAll(ls);
        int li = Math.max(0, ls.indexOf(lang[game]) + 1);
        if (li == 0) lang[game] = "";
        row("Language", langOpts.toArray(new String[0]), li, k -> lang[game] = k == 0 ? "" : ls.get(k - 1));
        row("Battle resolution (lines)", RES, res[game], k -> res[game] = k);
        String hint = RES_HINT[res[game]];
        if (!hint.isEmpty()) { TextView ht = text(hint, 11, 0xFF6B7280, false); settings.addView(ht); }
        row("Picture", FILTER, filter[game], k -> filter[game] = k);
        row("Menus", new String[]{"Original 4:3", "Wide"}, wideOn ? 1 : 0, k -> wideOn = k == 1);
        row("Vibration", new String[]{"Off", "On"}, hapticOn ? 1 : 0, k -> hapticOn = k == 1);
        row("Log file (for bug reports)", new String[]{"Off", "On"}, logOn ? 1 : 0, k -> logOn = k == 1);

        TextView fl = text("Game folder", 12, 0xFF9CA3AF, false);
        fl.setPadding(0, px(14), 0, px(4));
        settings.addView(fl);
        LinearLayout fr = new LinearLayout(this);
        fr.setGravity(Gravity.CENTER_VERTICAL);
        folderText = text(folder != null ? folder.replace(Environment.getExternalStorageDirectory().getPath(), "Internal storage") : "—", 13, Color.WHITE, false);
        fr.addView(folderText, new LinearLayout.LayoutParams(0, -2, 1f));
        TextView ch = text("CHANGE", 12, ACCENT[game], true);
        ch.setPadding(px(12), px(6), px(12), px(6));
        ch.setBackground(round(0, dp(14), px(1), ACCENT[game]));
        ch.setOnClickListener(x -> pickFolder());
        fr.addView(ch);
        settings.addView(fr);
    }

    interface Pick { void on(int k); }

    void row(String label, String[] opts, int sel, Pick pick) {
        TextView l = text(label, 12, 0xFF9CA3AF, false);
        l.setPadding(0, px(12), 0, px(6));
        settings.addView(l);
        HorizontalScrollView hs = new HorizontalScrollView(this);
        hs.setHorizontalScrollBarEnabled(false);
        LinearLayout chips = new LinearLayout(this);
        for (int k = 0; k < opts.length; k++) {
            TextView c = text(opts[k], 14, k == sel ? Color.WHITE : 0xFFD1D5DB, k == sel);
            c.setPadding(px(14), px(8), px(14), px(8));
            c.setBackground(k == sel ? round(ACCENT[game] & 0x00FFFFFF | 0x66000000, dp(18), px(2), ACCENT[game]) : round(0x22FFFFFF, dp(18), 0, 0));
            LinearLayout.LayoutParams cl = new LinearLayout.LayoutParams(-2, -2);
            cl.rightMargin = px(8);
            final int kk = k;
            c.setOnClickListener(x -> { pick.on(kk); save(); buildSettings(); });
            chips.addView(c, cl);
        }
        hs.addView(chips);
        settings.addView(hs);
    }

    void pickFolder() {
        try {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            startActivityForResult(i, REQ_FOLDER);
        } catch (Exception e) { warn.setText("No folder picker on this device"); }
    }

    @Override
    protected void onActivityResult(int req, int result, Intent data) {
        super.onActivityResult(req, result, data);
        if (req != REQ_FOLDER || result != RESULT_OK || data == null || data.getData() == null) return;
        // a folder on the shared storage: "primary:Games/RA2" is /storage/emulated/0/Games/RA2
        String id = DocumentsContract.getTreeDocumentId(data.getData());
        String path = null;
        if (id != null && id.startsWith("primary:")) path = Environment.getExternalStorageDirectory().getPath() + "/" + id.substring(8);
        else if (id != null && id.contains(":")) path = "/storage/" + id.substring(0, id.indexOf(':')) + "/" + id.substring(id.indexOf(':') + 1);
        if (path != null) {
            while (path.endsWith("/")) path = path.substring(0, path.length() - 1);
            folder = path;
            refresh();
        }
    }

    void start() {
        File exe = exeIn(folder, EXE[game]);
        if (!hasAccess() || exe == null) { refresh(); warn.setVisibility(View.VISIBLE); if (exe == null && hasAccess()) warn.setText(EXE[game] + " is not in the game folder"); return; }
        save();
        write(f("gamepath_" + TAG[game] + ".txt"), exe.getPath());
        write(f("autostart_" + TAG[game]), "1");
        Intent i = new Intent(this, game == 0 ? Ra2Activity.class : MainActivity.class);
        i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        startActivity(i);
    }
}
