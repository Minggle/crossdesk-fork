package cn.crossdesk.mobile;

import org.json.JSONArray;
import org.json.JSONObject;
import java.util.Locale;
import java.util.UUID;

/** Pure-Java account protocol state machine shared by AccountPanel and JVM/Android tests. */
final class AccountState {
    interface TokenStore {
        String get(String key) throws Exception;
        void put(String key, String value) throws Exception;
        void remove(String key);
    }
    interface Callbacks {
        void send(JSONObject request, String requestId);
        void connect(String deviceId, String ticket);
        void startTimeout();
        void cancelTimeout();
        void changed();
    }

    private final TokenStore store;
    private final Callbacks callbacks;
    private final String requestPrefix = "account-" + UUID.randomUUID() + "-";
    private long sequence;
    String scope = "", device = "", token = "", username = "", pending = "", action = "", message = "";
    boolean messageIsError = true, connected, remember;
    JSONArray devices = new JSONArray();

    AccountState(TokenStore store, Callbacks callbacks) {
        this.store = store;
        this.callbacks = callbacks;
    }

    static String serverScope(String server, int port) {
        String host = server == null ? "" : server.trim().toLowerCase(Locale.ROOT);
        if (host.isEmpty() || port < 1 || port > 65535) return "";
        return "account:" + new JSONArray().put(host).put(port);
    }

    void configure(String server, int port, String id, boolean ready) {
        String next = serverScope(server, port);
        String nextId = id == null ? "" : id;
        if (next.isEmpty()) ready = false;
        boolean serverChanged = !next.equals(scope);
        boolean deviceChanged = !nextId.isEmpty() && !device.isEmpty() && !device.equals(nextId);
        boolean changed = serverChanged || deviceChanged;
        if (changed) {
            scope = next;
            device = nextId;
            token = username = pending = action = message = "";
            messageIsError = true;
            remember = false;
            devices = new JSONArray();
            callbacks.cancelTimeout();
            if (serverChanged && !scope.isEmpty()) {
                try {
                    String saved = store.get(scope);
                    token = saved == null ? "" : saved;
                    remember = !token.isEmpty();
                } catch (Exception e) {
                    message = "无法读取保存的登录状态。";
                    messageIsError = true;
                }
            }
        } else if (!nextId.isEmpty()) {
            device = nextId;
        }
        boolean resumed = ready && (!connected || changed);
        connected = ready;
        if (!ready) {
            pending = "";
            callbacks.cancelTimeout();
        }
        if (resumed && !token.isEmpty()) {
            request("resume", new JSONObject());
            return;
        }
        if (changed || resumed || !ready) callbacks.changed();
    }

    boolean request(String operation, JSONObject value) {
        if (!pending.isEmpty()) return false;
        if (scope.isEmpty()) {
            message = "请先在设置中配置自建服务器。";
            messageIsError = true;
            callbacks.changed();
            return false;
        }
        if (!connected) {
            message = "请先连接自建服务器。";
            messageIsError = true;
            callbacks.changed();
            return false;
        }
        try {
            action = operation;
            pending = requestPrefix + (++sequence);
            message = "";
            messageIsError = true;
            value.put("type", "account_request").put("action", operation).put("request_id", pending);
            if (!operation.equals("register") && !operation.equals("login")) value.put("token", token);
            callbacks.startTimeout();
            callbacks.send(value, pending);
            callbacks.changed();
            return true;
        } catch (Exception e) {
            pending = "";
            callbacks.cancelTimeout();
            message = "无法发送请求。";
            messageIsError = true;
            callbacks.changed();
            return false;
        }
    }

    void receive(JSONObject reply) {
        if (reply == null || pending.isEmpty() || !pending.equals(reply.optString("request_id"))) return;
        callbacks.cancelTimeout();
        pending = "";
        if (!reply.optBoolean("ok")) {
            String error = reply.optString("error");
            message = errorMessage(error);
            messageIsError = true;
            if ("session_expired".equals(error)) {
                token = username = "";
                devices = new JSONArray();
                if (!scope.isEmpty()) store.remove(scope);
            }
            callbacks.changed();
            return;
        }
        try {
            if (reply.has("user")) username = reply.getJSONObject("user").getString("username");
            if (reply.has("token")) {
                token = reply.getString("token");
                if (!scope.isEmpty()) {
                    if (remember) store.put(scope, token);
                    else store.remove(scope);
                }
            }
            if (reply.has("devices")) devices = reply.getJSONArray("devices");
            if ("logout".equals(action) || "password".equals(action)) {
                token = username = "";
                devices = new JSONArray();
                if (!scope.isEmpty()) store.remove(scope);
                message = "password".equals(action) ? "密码已修改，请重新登录。" : "已退出登录。";
                messageIsError = false;
            } else if ("unbind".equals(action)) {
                message = "已解除关联，已建立的远控连接不受影响。";
                messageIsError = false;
            }
            if ("connect".equals(action)) {
                String target = reply.getString("device_id");
                String ticket = reply.getString("ticket");
                callbacks.changed();
                callbacks.connect(target, ticket);
                return;
            }
            if ("login".equals(action) || "register".equals(action) || "resume".equals(action)) {
                callbacks.changed();
                request("list", new JSONObject());
                return;
            }
            callbacks.changed();
        } catch (Exception e) {
            message = "登录状态保存或服务器响应异常，请重试。";
            messageIsError = true;
            callbacks.changed();
        }
    }

    void failed(String id) {
        if (!pending.isEmpty() && pending.equals(id)) {
            callbacks.cancelTimeout();
            pending = "";
            message = "服务器连接已断开。";
            messageIsError = true;
            callbacks.changed();
        }
    }

    void timedOut() {
        if (pending.isEmpty()) return;
        pending = "";
        message = "请求超时，请检查服务器版本和连接后重试。";
        messageIsError = true;
        callbacks.changed();
    }

    static String errorMessage(String code) {
        if (code == null) return "操作失败，请稍后重试。";
        return switch (code) {
            case "invalid_username" -> "用户名需为 3–32 位字母、数字、点、下划线或短横线。";
            case "invalid_password" -> "密码长度需为 10–128 字节。";
            case "username_unavailable" -> "该用户名已被使用。";
            case "invalid_credentials" -> "用户名或密码错误。";
            case "invalid_device_credentials" -> "设备 ID 或连接密码错误。";
            case "device_already_linked" -> "设备已关联其他账号，请先在原账号解绑。";
            case "device_not_linked" -> "设备未关联当前账号。";
            case "device_not_found" -> "设备不存在。";
            case "device_offline" -> "设备已离线。";
            case "device_limit" -> "最多可关联 100 台设备。";
            case "invalid_label" -> "备注过长或包含无效字符。";
            case "cannot_connect_self" -> "请选择另一台设备进行连接。";
            case "session_expired" -> "登录已失效，请重新登录。";
            case "device_authentication_required" -> "设备身份未认证，请重新连接服务器。";
            case "rate_limited" -> "操作过于频繁，请稍后重试。";
            case "busy" -> "服务器繁忙，请稍后重试。";
            case "service_unavailable" -> "账号服务暂不可用，请稍后重试。";
            default -> "操作失败，请稍后重试。";
        };
    }
}
