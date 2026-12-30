package org.projectmonarch;

import android.content.Intent;
import android.os.Binder;
import android.os.IBinder;

/**
 * Stands for the process of Steam while a game is on the screen. Android stops processes without a
 * window after some seconds, but not those that the visible one is bound to.
 */
public final class Steam extends android.app.Service {
  @Override public IBinder onBind(Intent from) { return new Binder(); }
}
