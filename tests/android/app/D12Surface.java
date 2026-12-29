// SPDX-License-Identifier: Apache-2.0
package org.modavd.digitalis.testapp;
import android.app.Activity;
import android.os.Bundle;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import java.util.concurrent.CountDownLatch;

public final class D12Surface extends Activity implements SurfaceHolder.Callback {
    final CountDownLatch ready = new CountDownLatch(1);
    SurfaceHolder holder;
    private boolean created;
    @Override public void onCreate(Bundle b) {
        super.onCreate(b);
        SurfaceView view = new SurfaceView(this);
        holder = view.getHolder();
        holder.addCallback(this);
        holder.setFixedSize(73, 41);
        setContentView(view);
    }
    public void surfaceCreated(SurfaceHolder h) { created = true; }
    public void surfaceChanged(SurfaceHolder h, int format, int w, int height) {
        if (created && h == holder && w == 73 && height == 41) ready.countDown();
    }
    public void surfaceDestroyed(SurfaceHolder h) { created = false; }
}
