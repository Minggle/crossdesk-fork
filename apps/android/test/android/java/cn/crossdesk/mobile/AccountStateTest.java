package cn.crossdesk.mobile;

import org.json.JSONArray;
import org.json.JSONObject;
import org.junit.Test;
import java.util.ArrayDeque;
import java.util.HashMap;
import java.util.Map;
import static org.junit.Assert.*;

public class AccountStateTest {
    private static final class MemoryStore implements AccountState.TokenStore {
        final Map<String, String> values = new HashMap<>();
        boolean failRead;
        @Override public String get(String key) throws Exception {
            if (failRead) throw new IllegalStateException("keystore error");
            return values.getOrDefault(key, "");
        }
        @Override public void put(String key, String value) { values.put(key, value); }
        @Override public void remove(String key) { values.remove(key); }
    }

    private static final class Harness implements AccountState.Callbacks {
        final MemoryStore store = new MemoryStore();
        final ArrayDeque<JSONObject> sent = new ArrayDeque<>();
        final ArrayDeque<String> connected = new ArrayDeque<>();
        int timeoutStarts, timeoutCancels, changes;
        final AccountState state = new AccountState(store, this);
        @Override public void send(JSONObject request, String requestId) { sent.add(request); }
        @Override public void connect(String deviceId, String ticket) { connected.add(deviceId + "@" + ticket); }
        @Override public void startTimeout() { ++timeoutStarts; }
        @Override public void cancelTimeout() { ++timeoutCancels; }
        @Override public void changed() { ++changes; }
    }

    @Test public void emptyServerRejectedAndIsolatedFromStorage() throws Exception {
        Harness h = new Harness();
        h.state.configure("", 9099, "100000001", true);
        assertEquals("", h.state.scope);
        assertFalse(h.state.connected);
        assertFalse(h.state.request("login", new JSONObject()));
        assertTrue(h.state.messageIsError);
        assertTrue(h.store.values.isEmpty());
    }

    @Test public void loginRememberResumeServerIsolationAndTicketDelivery() throws Exception {
        Harness h = new Harness();
        h.state.configure("Example.TEST", 9099, "100000001", true);
        String scopeA = AccountState.serverScope("example.test", 9099);
        assertEquals(scopeA, h.state.scope);
        h.state.remember = true;
        assertTrue(h.state.request("login", new JSONObject().put("username", "owner").put("password", "secret-pass-1")));
        JSONObject loginReq = h.sent.remove();
        assertEquals("account_request", loginReq.getString("type"));
        assertFalse(loginReq.has("token"));
        String token = "a".repeat(64);
        h.state.receive(new JSONObject().put("request_id", loginReq.getString("request_id")).put("ok", true)
                .put("token", token).put("user", new JSONObject().put("username", "owner")));
        assertEquals(token, h.store.values.get(scopeA));
        JSONObject listReq = h.sent.remove();
        assertEquals("list", listReq.getString("action"));
        assertEquals(token, listReq.getString("token"));
        h.state.receive(new JSONObject().put("request_id", listReq.getString("request_id")).put("ok", true)
                .put("devices", new JSONArray().put(new JSONObject().put("device_id", "200000002").put("online", true))));
        assertEquals(1, h.state.devices.length());
        assertEquals("", h.state.pending);

        // Connect ticket delivery.
        assertTrue(h.state.request("connect", new JSONObject().put("device_id", "200000002")));
        JSONObject connReq = h.sent.remove();
        h.state.receive(new JSONObject().put("request_id", connReq.getString("request_id")).put("ok", true)
                .put("device_id", "200000002").put("ticket", "cdat_" + "b".repeat(64)));
        assertEquals("200000002@cdat_" + "b".repeat(64), h.connected.remove());

        // Disconnect retains session, reconnect resumes.
        h.state.configure("example.test", 9099, "", false);
        assertEquals(token, h.state.token);
        h.state.configure("example.test", 9099, "100000001", true);
        JSONObject resumeReq = h.sent.remove();
        assertEquals("resume", resumeReq.getString("action"));

        // Switch server clears state and ignores late reply from server A.
        h.state.configure("other.test", 9099, "100000001", true);
        assertEquals("", h.state.token);
        assertEquals("", h.state.username);
        assertEquals(0, h.state.devices.length());
        h.state.receive(new JSONObject().put("request_id", resumeReq.getString("request_id")).put("ok", true)
                .put("user", new JSONObject().put("username", "owner")));
        assertEquals("", h.state.username);

        // Switching back to server A loads remembered token and resumes.
        h.state.configure("example.test", 9099, "100000001", true);
        assertEquals(token, h.state.token);
        JSONObject resumeAgain = h.sent.remove();
        assertEquals("resume", resumeAgain.getString("action"));
        h.state.receive(new JSONObject().put("request_id", resumeAgain.getString("request_id")).put("ok", false)
                .put("error", "session_expired"));
        assertEquals("", h.state.token);
        assertFalse(h.store.values.containsKey(scopeA));
    }

    @Test public void unbindLogoutPasswordChangeTimeoutAndFailure() throws Exception {
        Harness h = new Harness();
        h.state.configure("127.0.0.1", 19099, "100000001", true);
        h.state.token = "c".repeat(64);
        h.state.username = "owner";

        assertTrue(h.state.request("unbind", new JSONObject().put("device_id", "200000002")));
        JSONObject unbind = h.sent.remove();
        h.state.receive(new JSONObject().put("request_id", unbind.getString("request_id")).put("ok", true)
                .put("devices", new JSONArray()));
        assertFalse(h.state.messageIsError);
        assertTrue(h.state.message.contains("已解除关联"));

        assertTrue(h.state.request("list", new JSONObject()));
        h.sent.remove();
        h.state.timedOut();
        assertEquals("", h.state.pending);
        assertTrue(h.state.messageIsError);
        assertTrue(h.state.message.contains("超时"));

        assertTrue(h.state.request("list", new JSONObject()));
        String failedId = h.sent.remove().getString("request_id");
        h.state.failed(failedId);
        assertEquals("", h.state.pending);
        assertTrue(h.state.messageIsError);

        assertTrue(h.state.request("password", new JSONObject().put("current_password", "old-pass-01").put("new_password", "new-pass-02")));
        JSONObject pw = h.sent.remove();
        h.state.receive(new JSONObject().put("request_id", pw.getString("request_id")).put("ok", true));
        assertEquals("", h.state.token);
        assertEquals("", h.state.username);
        assertFalse(h.state.messageIsError);
        assertTrue(h.state.message.contains("密码已修改"));
    }

    public static void main(String[] args) throws Exception {
        AccountStateTest test = new AccountStateTest();
        test.emptyServerRejectedAndIsolatedFromStorage();
        test.loginRememberResumeServerIsolationAndTicketDelivery();
        test.unbindLogoutPasswordChangeTimeoutAndFailure();
        System.out.println("PASS Android AccountState unit tests");
    }
}
