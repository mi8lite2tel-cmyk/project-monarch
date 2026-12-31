// What android/logs.cpp uses of Android. run.sh cuts this at the lines "file".
// file android/content/DialogInterface.java
package android.content;
public interface DialogInterface { interface OnClickListener { void onClick(DialogInterface dialog, int which); } }
// file android/content/Context.java
package android.content;
public class Context {
  public ClassLoader getClassLoader() { return Context.class.getClassLoader(); }
  public String getPackageName() { return "org.example.app"; }
  public Object getSystemService(String name) { return new android.app.ActivityManager(); }
  public void startActivity(Intent i) { System.out.println("starts an app"); }
}
// file android/content/Intent.java
package android.content;
public class Intent {
  public Intent(String action) {}
  public Intent setType(String type) { return this; }
  public Intent putExtra(String name, String value) { return this; }
  public Intent putExtra(String name, android.os.Parcelable value) { return this; }
  public Intent addFlags(int flags) { return this; }
  public static Intent createChooser(Intent what, CharSequence title) { return what; }
}
// file android/os/Parcelable.java
package android.os;
public interface Parcelable {}
// file android/net/Uri.java
package android.net;
public class Uri implements android.os.Parcelable { public static Uri parse(String s) { return new Uri(); } }
// file android/app/ActivityManager.java
package android.app;
public class ActivityManager {
  public java.util.List<String> getHistoricalProcessExitReasons(String name, int id, int most) { 
    java.io.File f = new java.io.File("ends");
    if (!f.exists()) return java.util.Arrays.asList("a crash");
    try { return java.nio.file.Files.readAllLines(f.toPath()); } catch (java.io.IOException e) { throw new RuntimeException(e); }
  }
}
// file android/widget/Toast.java
package android.widget;
public class Toast {
  private CharSequence text;
  public static Toast makeText(android.content.Context c, CharSequence text, int length) { Toast t = new Toast(); t.text = text; return t; }
  public void show() { System.out.println(text); }
}
// file android/app/AlertDialog.java
package android.app;
import android.content.DialogInterface;
public class AlertDialog implements DialogInterface {
  private static DialogInterface.OnClickListener listener;
  /** What the finger of the player does. */
  public static void press(int button) { listener.onClick(new AlertDialog(), button); }
  public static class Builder {
    public Builder(android.content.Context c, int theme) {}
    public Builder setTitle(CharSequence s) { System.out.println(s); return this; }
    public Builder setMessage(CharSequence s) { System.out.println(s); return this; }
    private Builder button(CharSequence s, DialogInterface.OnClickListener l) { System.out.println(s); listener = l; return this; }
    public Builder setPositiveButton(CharSequence s, DialogInterface.OnClickListener l) { return button(s, l); }
    public Builder setNegativeButton(CharSequence s, DialogInterface.OnClickListener l) { return button(s, l); }
    public Builder setNeutralButton(CharSequence s, DialogInterface.OnClickListener l) { return button(s, l); }
    public AlertDialog show() { return new AlertDialog(); }
  }
}
