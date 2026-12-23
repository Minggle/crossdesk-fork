package cn.crossdesk.mobile;

import android.os.Handler;
import android.os.Looper;
import org.json.JSONObject;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.function.BiFunction;
import java.util.function.Consumer;
import javax.net.ssl.HttpsURLConnection;

/** Main-thread local-app checks triggered by visits, session endings and manual requests. */
final class AppUpdateChecker {
    static final String RELEASES_API_URL =
            "https://api.github.com/repos/Minggle/crossdesk-fork/releases/latest";
    static final String RELEASES_PAGE_URL =
            "https://github.com/Minggle/crossdesk-fork/releases/latest";

    enum Status { IDLE, CHECKING, UP_TO_DATE, AVAILABLE, FAILED }
    private final String currentVersion;
    private final RemoteVersionCheck.Fetcher fetcher;
    private final BiFunction<String, byte[], String> compare;
    private final Runnable changed;
    private RemoteVersionCheck.Cancellation request;
    private boolean enabled;
    private long generation;
    Status status = Status.IDLE;
    String availableVersion = "";
    AppUpdatePackage updatePackage;

    AppUpdateChecker(String currentVersion, Runnable changed) {
        this(currentVersion, GitHubReleaseRequest::start,
                AppUpdateChecker::compareGitHubRelease, changed);
    }

    AppUpdateChecker(String currentVersion, RemoteVersionCheck.Fetcher fetcher,
                     BiFunction<String, byte[], String> compare, Runnable changed) {
        this.currentVersion = currentVersion; this.fetcher = fetcher;
        this.compare = compare;
        this.changed = changed;
    }

    boolean updateAvailable() { return !availableVersion.isEmpty(); }

    void setEnabled(boolean value) {
        if (enabled == value) return;
        enabled = value;
        if (enabled) { checkNow(); return; }
        ++generation;
        if (request != null) request.cancel();
        request = null;
        if (status == Status.CHECKING) {
            status = updateAvailable() ? Status.AVAILABLE : Status.IDLE;
        }
        changed.run();
    }

    void checkNow() {
        if (!enabled || status == Status.CHECKING) return;
        status = Status.CHECKING;
        changed.run();
        long token = ++generation;
        request = fetcher.fetch(data -> {
            if (!enabled || token != generation) return;
            request = null;
            String result = data == null ? null : compare.apply(currentVersion, data);
            if (result == null) {
                status = Status.FAILED;
            } else {
                availableVersion = result;
                updatePackage = updateAvailable() ? AppUpdatePackage.fromManifest(data, result) : null;
                status = updateAvailable() ? Status.AVAILABLE : Status.UP_TO_DATE;
            }
            changed.run();
        });
    }

    private static String compareGitHubRelease(String currentVersion, byte[] data) {
        try {
            JSONObject release = new JSONObject(new String(data, StandardCharsets.UTF_8));
            String tag = release.optString("tag_name", "").trim();
            if (tag.isEmpty()) return "";
            String normalized = (tag.startsWith("v") || tag.startsWith("V"))
                    ? tag.substring(1) : tag;
            byte[] versionJson = new JSONObject().put("version", tag)
                    .toString().getBytes(StandardCharsets.UTF_8);
            return NativeSession.nHasAppUpdate(currentVersion, versionJson) ? normalized : "";
        } catch (Exception ignored) {
            return null;
        }
    }

    private static final class GitHubReleaseRequest
            implements RemoteVersionCheck.Cancellation, Runnable {
        private static final int MAX_BYTES = 256 * 1024;
        private final Handler main = new Handler(Looper.getMainLooper());
        private final Consumer<byte[]> completion;
        private final Runnable timeout = () -> finish(null);
        private volatile boolean cancelled;
        private HttpsURLConnection connection;

        private GitHubReleaseRequest(Consumer<byte[]> completion) {
            this.completion = completion;
        }

        static RemoteVersionCheck.Cancellation start(Consumer<byte[]> completion) {
            GitHubReleaseRequest request = new GitHubReleaseRequest(completion);
            request.main.postDelayed(request.timeout, 15000);
            Thread worker = new Thread(request, "CrossDesk custom update check");
            worker.setDaemon(true);
            worker.start();
            return request;
        }

        @Override public void run() {
            byte[] result = null;
            HttpsURLConnection opened = null;
            try {
                opened = (HttpsURLConnection) new URL(RELEASES_API_URL).openConnection();
                synchronized (this) {
                    if (cancelled) return;
                    connection = opened;
                }
                opened.setConnectTimeout(5000);
                opened.setReadTimeout(10000);
                opened.setUseCaches(false);
                opened.setRequestProperty("Accept", "application/vnd.github+json");
                opened.setRequestProperty("User-Agent", "CrossDesk-Custom-Android");
                int code = opened.getResponseCode();
                if (code == 404) {
                    result = "{}".getBytes(StandardCharsets.UTF_8);
                } else if (code == 200 && opened.getContentLengthLong() <= MAX_BYTES) {
                    try (InputStream input = opened.getInputStream();
                         ByteArrayOutputStream output = new ByteArrayOutputStream()) {
                        byte[] buffer = new byte[4096];
                        int count;
                        while (!cancelled && (count = input.read(buffer)) != -1) {
                            if (output.size() + count > MAX_BYTES) return;
                            output.write(buffer, 0, count);
                        }
                        if (!cancelled) result = output.toByteArray();
                    }
                }
            } catch (Exception ignored) {
                // Network errors report Status.FAILED without crashing.
            } finally {
                if (opened != null) opened.disconnect();
                byte[] response = result;
                main.post(() -> finish(response));
            }
        }

        private void finish(byte[] response) {
            if (cancelled) return;
            cancel();
            completion.accept(response);
        }

        @Override public void cancel() {
            HttpsURLConnection active;
            synchronized (this) {
                cancelled = true;
                active = connection;
                connection = null;
            }
            main.removeCallbacks(timeout);
            if (active != null) active.disconnect();
        }
    }
}
