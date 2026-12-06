package cn.family.smartdoor;

import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;
import android.webkit.JavascriptInterface;
import android.widget.Toast;

import androidx.core.content.FileProvider;

import com.getcapacitor.BridgeActivity;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.net.URL;
import java.net.URLConnection;

public class MainActivity extends BridgeActivity {

    /* 只允许打开本站的更新包地址，避免被页面脚本利用打开任意链接 */
    private static final String UPDATE_HOST_PREFIX = "https://cdn.jsdelivr.net/gh/3393931673/smart-door@release/";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (getBridge() != null && getBridge().getWebView() != null) {
            getBridge().getWebView().addJavascriptInterface(new UpdateBridge(), "DoorNative");
        }
    }

    public class UpdateBridge {
        @JavascriptInterface
        public void openUrl(String url) {
            if (url == null || !url.startsWith(UPDATE_HOST_PREFIX)) {
                return;
            }
            try {
                Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse(url));
                intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                startActivity(intent);
            } catch (Exception ignored) {
            }
        }

        /* App 内下载 APK，下载完成后自动打开系统安装界面 */
        @JavascriptInterface
        public void downloadAndInstall(final String url) {
            if (url == null || !url.startsWith(UPDATE_HOST_PREFIX)) {
                return;
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O &&
                    !getPackageManager().canRequestPackageInstalls()) {
                runOnUiThread(() -> {
                    Toast.makeText(MainActivity.this,
                            "请允许本应用安装未知应用，然后再次点击更新",
                            Toast.LENGTH_LONG).show();
                    try {
                        Intent intent = new Intent(
                                Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                                Uri.parse("package:" + getPackageName()));
                        startActivity(intent);
                    } catch (Exception ignored) {
                    }
                });
                return;
            }

            runOnUiThread(() -> Toast.makeText(MainActivity.this,
                    "正在下载更新…", Toast.LENGTH_SHORT).show());

            new Thread(() -> {
                File apk = new File(getCacheDir(), "door_update.apk");
                try {
                    URLConnection conn = new URL(url).openConnection();
                    conn.setConnectTimeout(15000);
                    conn.setReadTimeout(60000);
                    try (InputStream in = conn.getInputStream();
                         FileOutputStream out = new FileOutputStream(apk)) {
                        byte[] buf = new byte[8192];
                        int n;
                        while ((n = in.read(buf)) > 0) {
                            out.write(buf, 0, n);
                        }
                    }
                    if (apk.length() < 1024 * 1024) {
                        throw new Exception("apk too small");
                    }
                    runOnUiThread(() -> installApk(apk));
                } catch (Exception e) {
                    runOnUiThread(() -> Toast.makeText(MainActivity.this,
                            "下载更新失败，请检查网络后重试", Toast.LENGTH_LONG).show());
                }
            }).start();
        }
    }

    private void installApk(File apk) {
        try {
            Uri uri = FileProvider.getUriForFile(
                    this, getPackageName() + ".fileprovider", apk);
            Intent intent = new Intent(Intent.ACTION_VIEW);
            intent.setDataAndType(uri, "application/vnd.android.package-archive");
            intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            startActivity(intent);
        } catch (Exception e) {
            Toast.makeText(this, "无法打开安装界面，请到文件管理器手动安装",
                    Toast.LENGTH_LONG).show();
        }
    }
}
