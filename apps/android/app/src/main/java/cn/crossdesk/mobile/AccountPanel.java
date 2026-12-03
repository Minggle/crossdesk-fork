package cn.crossdesk.mobile;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.Dialog;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.view.View;
import android.widget.*;
import org.json.JSONArray;
import org.json.JSONObject;
import java.util.function.BiConsumer;

/** Account UI stays on the main thread; protocol state delegates to AccountState. */
final class AccountPanel implements AutoCloseable {
    interface Sender { void send(JSONObject request, String requestId); }
    private final Activity activity;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final AccountState state;
    private boolean registering;
    private Dialog dialog;
    private LinearLayout content,rows;
    private TextView notice;
    private final Runnable timeout=this::onTimeout;
    private void onTimeout(){state.timedOut();}
    private final Runnable refresh=new Runnable(){public void run(){
        if(dialog==null||!dialog.isShowing())return;
        if(state.connected&&!state.token.isEmpty()&&state.pending.isEmpty())state.request("list",new JSONObject());
        handler.postDelayed(this,15000);
    }};
    AccountPanel(Activity activity,Sender sender,BiConsumer<String,String> connect){
        this.activity=activity;
        SecretStore secrets=new SecretStore(activity);
        AccountState.TokenStore store=new AccountState.TokenStore(){
            @Override public String get(String key)throws Exception{return secrets.get(key);}
            @Override public void put(String key,String value)throws Exception{secrets.put(key,value);}
            @Override public void remove(String key){secrets.remove(key);}
        };
        this.state=new AccountState(store,new AccountState.Callbacks(){
            @Override public void send(JSONObject request,String requestId){sender.send(request,requestId);}
            @Override public void connect(String deviceId,String ticket){if(dialog!=null)dialog.dismiss();connect.accept(deviceId,ticket);}
            @Override public void startTimeout(){handler.removeCallbacks(timeout);handler.postDelayed(timeout,20000);}
            @Override public void cancelTimeout(){handler.removeCallbacks(timeout);}
            @Override public void changed(){render();}
        });
    }
    void configure(String server,int port,String id,boolean ready){
        state.configure(server,port,id,ready);
    }
    void show(){
        if(dialog==null){
            dialog=new Dialog(activity);dialog.setTitle("我的设备 / 账号");
            ScrollView scroll=new ScrollView(activity);content=column();content.setPadding(dp(20),dp(20),dp(20),dp(20));scroll.addView(content);dialog.setContentView(scroll);
            dialog.setOnDismissListener(d->handler.removeCallbacks(refresh));
        }
        render();dialog.show();
        int available=activity.getResources().getDisplayMetrics().widthPixels-dp(24);
        dialog.getWindow().setLayout(Math.min(available,dp(640)),-2);
        handler.removeCallbacks(refresh);handler.postDelayed(refresh,15000);
        if(state.connected&&!state.token.isEmpty()&&state.pending.isEmpty())state.request("list",new JSONObject());
    }
    private JSONObject fields(String... pairs){
        JSONObject value=new JSONObject();try{for(int i=0;i<pairs.length;i+=2)value.put(pairs[i],pairs[i+1]);}catch(Exception ignored){}return value;
    }
    void receive(JSONObject reply){state.receive(reply);}
    void failed(String id){state.failed(id);}
    private void updateNotice(){
        if(notice==null)return;
        boolean busy=!state.pending.isEmpty();
        notice.setText(busy?"正在处理…":state.scope.isEmpty()?"请先在设置中配置自建服务器。":!state.connected?"服务器未连接":state.message);
        notice.setTextColor(busy?0xff486ba4:(!state.connected||state.scope.isEmpty()||state.messageIsError)?0xffa34a32:0xff238050);
    }
    private void render(){
        if(content==null)return;content.removeAllViews();
        title(state.username.isEmpty()?"登录 CrossDesk":"我的设备 · "+state.username);
        notice=new TextView(activity);content.addView(notice);updateNotice();
        if(state.username.isEmpty()){
            text("登录后可选择关联设备。账号仅用于当前自建服务器。");
            EditText name=input(content,"用户名",false),password=input(content,"账号密码",true);
            EditText confirmation=registering?input(content,"确认密码",true):null;
            CheckBox saved=new CheckBox(activity);saved.setText("记住登录");saved.setChecked(state.remember);content.addView(saved);
            button(content,registering?"注册并登录":"登录",()->{
                if(confirmation!=null&&!password.getText().toString().equals(confirmation.getText().toString())){state.message="两次密码不一致。";state.messageIsError=true;updateNotice();return;}
                state.remember=saved.isChecked();JSONObject value=fields("username",name.getText().toString().trim(),"password",password.getText().toString());password.setText("");if(confirmation!=null)confirmation.setText("");state.request(registering?"register":"login",value);
            });
            button(content,registering?"已有账号，去登录":"创建账号",()->{registering=!registering;render();});
        }else{
            text("登录不会自动关联本机。请选择要关联的设备。");
            Button bindSelf=button(content,"关联本机 "+state.device,()->state.request("bind",fields("device_id",state.device,"label",android.os.Build.MODEL)));
            bindSelf.setEnabled(state.connected&&!state.device.isEmpty());
            button(content,"关联另一台设备",()->bindDialog());
            button(content,"刷新设备",()->state.request("list",new JSONObject()));
            rows=column();content.addView(rows);
            if(state.devices.length()==0)text("尚未关联设备");
            for(int i=0;i<state.devices.length();i++){
                JSONObject row=state.devices.optJSONObject(i);if(row==null)continue;
                String id=row.optString("device_id"),label=row.optString("label"),platform=row.optString("platform");
                TextView title=new TextView(activity);title.setText((label.isEmpty()?id:label)+"\n"+id+" · "+platform+" · "+(row.optBoolean("online")?"在线":"离线"));title.setPadding(0,dp(14),0,dp(4));rows.addView(title);
                LinearLayout actions=new LinearLayout(activity);actions.setOrientation(LinearLayout.HORIZONTAL);rows.addView(actions);
                Button remote=button(actions,id.equals(state.device)?"本机":"连接",()->state.request("connect",fields("device_id",id)));remote.setEnabled(state.connected&&row.optBoolean("online")&&!id.equals(state.device));
                button(actions,"备注",()->{EditText edit=new EditText(activity);edit.setText(label);new AlertDialog.Builder(activity).setTitle("设备备注").setView(edit).setNegativeButton("取消",null).setPositiveButton("保存",(d,w)->state.request("rename",fields("device_id",id,"label",edit.getText().toString()))).show();});
                button(actions,"解绑",()->new AlertDialog.Builder(activity).setTitle("解除关联？").setMessage("解绑后不能通过账号发起新连接。已建立的远控不会自动断开。").setNegativeButton("取消",null).setPositiveButton("确认解绑",(d,w)->state.request("unbind",fields("device_id",id))).show());
            }
            button(content,"修改账号密码",()->passwordDialog());
            button(content,"退出登录",()->state.request("logout",new JSONObject()));
        }
        if(!state.pending.isEmpty())setEnabled(content,false);
    }
    private void bindDialog(){
        LinearLayout form=column();EditText id=input(form,"设备 ID",false),password=input(form,"设备连接密码",true);
        new AlertDialog.Builder(activity).setTitle("关联设备").setView(form).setNegativeButton("取消",null).setPositiveButton("关联",(d,w)->{JSONObject value=fields("device_id",id.getText().toString().trim(),"device_password",password.getText().toString());password.setText("");state.request("bind",value);}).show();
    }
    private void passwordDialog(){
        LinearLayout form=column();EditText old=input(form,"当前密码",true),next=input(form,"新密码（至少 10 字节）",true),confirmation=input(form,"确认新密码",true);
        AlertDialog change=new AlertDialog.Builder(activity).setTitle("修改密码").setMessage("修改后所有设备上的账号登录都会失效。").setView(form).setNegativeButton("取消",null).setPositiveButton("修改",null).create();change.show();
        change.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v->{
            if(!next.getText().toString().equals(confirmation.getText().toString())){confirmation.setError("两次密码不一致");return;}
            JSONObject value=fields("current_password",old.getText().toString(),"new_password",next.getText().toString());old.setText("");next.setText("");confirmation.setText("");change.dismiss();state.request("password",value);
        });
    }
    private LinearLayout column(){LinearLayout layout=new LinearLayout(activity);layout.setOrientation(LinearLayout.VERTICAL);return layout;}
    private int dp(int n){return Math.round(n*activity.getResources().getDisplayMetrics().density);}
    private void title(String value){TextView text=new TextView(activity);text.setText(value);text.setTextSize(22);text.setPadding(0,0,0,dp(12));content.addView(text);}
    private void text(String value){TextView text=new TextView(activity);text.setText(value);text.setPadding(0,dp(8),0,dp(8));content.addView(text);}
    private EditText input(LinearLayout parent,String hint,boolean secret){EditText field=new EditText(activity);field.setHint(hint);field.setContentDescription(hint);field.setSingleLine(true);field.setInputType(InputType.TYPE_CLASS_TEXT|(secret?InputType.TYPE_TEXT_VARIATION_PASSWORD:InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS));field.setImportantForAutofill(View.IMPORTANT_FOR_AUTOFILL_NO);parent.addView(field);return field;}
    private Button button(LinearLayout parent,String title,Runnable action){Button button=new Button(activity);button.setText(title);button.setOnClickListener(v->action.run());parent.addView(button);return button;}
    private void setEnabled(android.view.ViewGroup group,boolean enabled){for(int i=0;i<group.getChildCount();i++){View child=group.getChildAt(i);if(child instanceof android.view.ViewGroup nested)setEnabled(nested,enabled);else child.setEnabled(enabled);}}
    @Override public void close(){handler.removeCallbacksAndMessages(null);if(dialog!=null)dialog.dismiss();}
}
