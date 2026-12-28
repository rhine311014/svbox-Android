/* SPDX-License-Identifier: MIT */
package org.svbox.rootmanager;

import android.app.Activity;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.CompoundButton;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/**
 * Guest-side root manager. It holds no policy itself: every read and change
 * goes to the host broker over /dev/socket/svbox_su_mgr, which only accepts
 * this package. Approving a live prompt stays in the host UI.
 */
public class MainActivity extends Activity {
    private static final String SOCKET_PATH = "/dev/socket/svbox_su_mgr";

    private final Handler handler = new Handler(Looper.getMainLooper());
    private LinearLayout root;
    private boolean visible;
    private boolean loading;
    private String shown = ""; // what is on screen; redrawn only when it changes

    private final Runnable poll = new Runnable() {
        @Override public void run() {
            if (!visible) return;
            refresh();
            handler.postDelayed(this, 2000);
        }
    };

    @Override protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        ScrollView scroll = new ScrollView(this);
        root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(48, 48, 48, 48);
        scroll.addView(root);
        setContentView(scroll);
    }

    @Override protected void onResume() {
        super.onResume();
        visible = true;
        handler.post(poll);
    }

    @Override protected void onPause() {
        visible = false;
        handler.removeCallbacks(poll);
        super.onPause();
    }

    private String command(final String line) throws Exception {
        LocalSocket socket = new LocalSocket();
        try {
            socket.connect(new LocalSocketAddress(SOCKET_PATH,
                    LocalSocketAddress.Namespace.FILESYSTEM));
            OutputStream out = socket.getOutputStream();
            out.write((line + "\n").getBytes(StandardCharsets.UTF_8));
            out.flush();
            BufferedReader in = new BufferedReader(
                    new InputStreamReader(socket.getInputStream(), StandardCharsets.UTF_8));
            String answer = in.readLine();
            if (answer == null) throw new Exception("empty answer");
            return answer;
        } finally {
            try { socket.close(); } catch (Exception ignored) {}
        }
    }

    private void refresh() {
        if (loading) return;
        loading = true;
        new Thread(new Runnable() {
            @Override public void run() {
                String state = null, modules = null;
                try {
                    state = command("state");
                    modules = command("modules");
                } catch (Exception ignored) {}
                final String stateText = state, modulesText = modules;
                handler.post(new Runnable() {
                    @Override public void run() {
                        loading = false;
                        show(stateText, modulesText);
                    }
                });
            }
        }).start();
    }

    private void show(String stateText, String modulesText) {
        String next = stateText + "\n" + modulesText;
        if (next.equals(shown)) return;
        shown = next;
        try {
            render(new JSONObject(stateText));
            if (modulesText != null) renderModules(new JSONObject(modulesText));
        } catch (Exception e) {
            renderError("无法连接 ROOT 管理服务：请确认已开启“允许应用申请 ROOT 权限”并重启设备。");
        }
    }

    private void changePolicy(final int uid, final String action) {
        new Thread(new Runnable() {
            @Override public void run() {
                boolean ok = false;
                try { ok = new JSONObject(command("policy " + uid + " " + action)).optBoolean("ok"); } catch (Exception ignored) {}
                final boolean saved = ok;
                handler.post(new Runnable() {
                    @Override public void run() {
                        if (!saved) Toast.makeText(MainActivity.this, "保存失败，请重试", Toast.LENGTH_SHORT).show();
                        shown = ""; // also puts a refused switch back
                        refresh();
                    }
                });
            }
        }).start();
    }

    private void renderModules(JSONObject state) {
        JSONArray modules = state.optJSONArray("modules");
        if (!state.optBoolean("ok") || modules == null) return;
        boolean requested = state.optBoolean("zygisk");
        String last = state.optString("lastZygiskDecision");
        boolean showZygisk = requested || (!last.isEmpty() && !last.equals("off"));
        if (modules.length() == 0 && !showZygisk) return;
        root.addView(text("模块", 19));
        boolean master = state.optBoolean("master");
        boolean safe = state.optBoolean("safe");
        root.addView(text(!master ? "模块功能未开启。"
                : safe ? "安全模式已开启，重启后不加载模块。" : "安装和开关请到 SVBox 的设备设置，重启设备后生效。", 15));
        if (showZygisk) {
            root.addView(text(requested ? "已打开 Zygisk 开关，当前版本没有加载器。" : "已关闭 Zygisk 开关。", 15));
            String reason;
            switch (last) {
                case "off": reason = "Zygisk 开关已关闭"; break;
                case "modules_off": reason = "模块总开关已关闭"; break;
                case "safe": reason = "安全模式已阻止加载"; break;
                case "auto_safe": reason = "连续启动失败，已自动停用"; break;
                case "counter_error": reason = "无法写入启动计数，已停用模块"; break;
                case "unavailable": reason = "加载器不可用，未启动 LSPosed，API 版本未验证"; break;
                default: reason = "暂无记录";
            }
            root.addView(text("上次启动检查（Zygisk）  " + reason, 15));
        }
        for (int i = 0; i < modules.length(); i++) {
            JSONObject m = modules.optJSONObject(i);
            if (m == null) continue;
            String enabled = !m.optBoolean("enabled") ? "已停用"
                    : !master || safe ? "已勾选，受总开关或安全模式限制" : "已勾选";
            root.addView(text(m.optString("name") + " " + m.optString("version") + " · " + enabled
                    + (m.optBoolean("hasZygisk") ? " · 跳过 Zygisk 部分" : ""), 15));
        }
    }

    private TextView text(String value, float size) {
        TextView view = new TextView(this);
        view.setText(value);
        view.setTextSize(size);
        return view;
    }

    private void renderError(String message) {
        root.removeAllViews();
        root.addView(text("ROOT 管理", 24));
        root.addView(text(message, 16));
    }

    private void render(JSONObject state) {
        root.removeAllViews();
        root.addView(text("ROOT 管理", 24));
        if (!state.optBoolean("ok")) {
            root.addView(text("管理服务返回错误。", 16));
            return;
        }
        JSONArray pending = state.optJSONArray("pending");
        int pendingCount = pending == null ? 0 : pending.length();
        root.addView(text(pendingCount > 0
                ? "有 " + pendingCount + " 个请求等待宿主确认。"
                : "应用申请 ROOT 时会在宿主弹窗确认。", 15));

        root.addView(text("已保存的授权", 19));
        JSONArray policies = state.optJSONArray("policies");
        if (policies == null || policies.length() == 0) {
            root.addView(text("还没有保存的授权。", 15));
        } else {
            for (int i = 0; i < policies.length(); i++) {
                JSONObject p = policies.optJSONObject(i);
                if (p == null) continue;
                final int uid = parseInt(p.optString("uid"));
                String pkg = p.optString("pkg");
                LinearLayout row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                TextView label = text((pkg.isEmpty() ? "UID " + uid : pkg) + "\nUID " + uid, 15);
                row.addView(label, new LinearLayout.LayoutParams(
                        0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
                Switch toggle = new Switch(this);
                toggle.setChecked(p.optBoolean("allow"));
                toggle.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
                    @Override public void onCheckedChanged(CompoundButton button, boolean checked) {
                        changePolicy(uid, checked ? "allow" : "deny");
                    }
                });
                row.addView(toggle);
                Button remove = new Button(this);
                remove.setText("移除");
                remove.setOnClickListener(new View.OnClickListener() {
                    @Override public void onClick(View v) { changePolicy(uid, "forget"); }
                });
                row.addView(remove);
                root.addView(row);
            }
        }

        root.addView(text("最近请求", 19));
        JSONArray log = state.optJSONArray("log");
        if (log == null || log.length() == 0) {
            root.addView(text("本次启动还没有请求记录。", 15));
        } else {
            int shown = Math.min(log.length(), 20);
            for (int i = 0; i < shown; i++) {
                JSONObject e = log.optJSONObject(i);
                if (e == null) continue;
                String pkg = e.optString("pkg");
                String cmd = e.optString("cmd");
                root.addView(text((pkg.isEmpty() ? "UID " + e.optString("uid") : pkg)
                        + " · " + (e.optBoolean("allow") ? "已允许" : "已拒绝")
                        + (cmd.isEmpty() ? "" : " · " + cmd), 14));
            }
        }
    }

    private static int parseInt(String value) {
        try { return Integer.parseInt(value); } catch (Exception e) { return -1; }
    }
}
