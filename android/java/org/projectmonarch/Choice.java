package org.projectmonarch;

import android.content.DialogInterface;

/** Tells android/logs.cpp which button of a question the player has pressed. */
public final class Choice implements DialogInterface.OnClickListener {
  private final int question;

  public Choice(int question) { this.question = question; }
  @Override public void onClick(DialogInterface dialog, int button) { chosen(question, button); }
  private static native void chosen(int question, int button);
}
