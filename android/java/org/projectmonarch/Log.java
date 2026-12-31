package org.projectmonarch;

import android.content.ContentValues;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import java.io.File;
import java.io.FileNotFoundException;

/** Gives the log out as a file, only to the app that the player chose for it (share() in android/main.cpp). */
public final class Log extends android.content.ContentProvider {
  private File file(Uri address) { return new File(new File(getContext().getFilesDir(), "log"), new File(String.valueOf(address.getLastPathSegment())).getName()); }

  @Override public ParcelFileDescriptor openFile(Uri address, String mode) throws FileNotFoundException {
    return ParcelFileDescriptor.open(file(address), ParcelFileDescriptor.MODE_READ_ONLY);
  }

  @Override public Cursor query(Uri address, String[] columns, String where, String[] values, String order) {
    if (columns == null) columns = new String[] {"_display_name", "_size"};
    Object[] row = new Object[columns.length];
    for (int i = 0; i < row.length; i++) row[i] = columns[i].equals("_display_name") ? file(address).getName() : columns[i].equals("_size") ? (Object) file(address).length() : null;
    MatrixCursor answer = new MatrixCursor(columns, 1);
    answer.addRow(row);
    return answer;
  }

  @Override public boolean onCreate() { return true; }
  @Override public String getType(Uri address) { return "text/plain"; }
  @Override public Uri insert(Uri address, ContentValues values) { return null; }
  @Override public int delete(Uri address, String where, String[] values) { return 0; }
  @Override public int update(Uri address, ContentValues values, String where, String[] all) { return 0; }
}
