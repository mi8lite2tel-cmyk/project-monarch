package org.projectmonarch;

import android.content.ComponentName;
import android.content.Intent;
import android.content.ServiceConnection;
import android.os.Bundle;
import android.os.IBinder;

/** The window of a game. It has a name of its own because Android gives it a process of its own. */
public final class Game extends android.app.NativeActivity implements ServiceConnection {
  @Override protected void onCreate(Bundle state) {
    super.onCreate(state);
    bindService(new Intent(this, Steam.class), this, BIND_AUTO_CREATE | BIND_IMPORTANT);
  }

  @Override public void onServiceConnected(ComponentName name, IBinder steam) {}
  @Override public void onServiceDisconnected(ComponentName name) {}
}
