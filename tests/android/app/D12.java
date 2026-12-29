// SPDX-License-Identifier: Apache-2.0
package org.modavd.digitalis.testapp;

import android.app.Instrumentation;
import android.content.Intent;
import android.content.res.AssetManager;
import android.graphics.Bitmap;
import android.os.SharedMemory;
import android.view.Surface;
import java.nio.ByteBuffer;
import java.util.concurrent.TimeUnit;

/** Only resources owned by this test APK are passed across the bridge. */
final class D12 {
    static { System.loadLibrary("probe"); }
    static native String pixels(boolean wrongTexture);
    static native String asset(AssetManager assets, boolean mutant);
    static native String bitmap(Bitmap bitmap);
    static native String window(Surface surface);
    static native String shared(SharedMemory memory);
    static native String descriptor(int fd);
    static String run(String name, Instrumentation runner) throws Exception {
        switch (name) {
            case "pixels": return pixels(false);
            case "pixels-mutant": return pixels(true);
            case "asset": case "asset-mutant":
                return asset(runner.getTargetContext().getAssets(), name.endsWith("-mutant"));
            case "bitmap": {
                Bitmap b = Bitmap.createBitmap(2, 1, Bitmap.Config.ARGB_8888);
                try {
                    b.setPixel(0, 0, 0xff12a43c);
                    b.setPixel(1, 0, 0xff7b39d6);
                    return bitmap(b);
                } finally { b.recycle(); }
            }
            case "window": {
                Intent i = new Intent(runner.getTargetContext(), D12Surface.class);
                i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                D12Surface a = (D12Surface) runner.startActivitySync(i);
                try {
                    if (!a.ready.await(90, TimeUnit.SECONDS))
                        throw new IllegalStateException("surface creation/resize timed out");
                    // The reference remains live while the UI thread inspects it.
                    final String[] r = {null};
                    // Android's pinned compile-only SDK bootclasspath does
                    // not supply LambdaMetafactory. Use normal Java objects.
                    runner.runOnMainSync(new Runnable() {
                        @Override public void run() { r[0] = window(a.holder.getSurface()); }
                    });
                    return r[0];
                } finally {
                    runner.runOnMainSync(new Runnable() {
                        @Override public void run() { a.finish(); }
                    });
                }
            }
            case "pfd": {
                android.os.ParcelFileDescriptor[] ends = android.os.ParcelFileDescriptor.createPipe();
                try (android.os.ParcelFileDescriptor read = ends[0];
                     android.os.ParcelFileDescriptor.AutoCloseOutputStream out =
                             new android.os.ParcelFileDescriptor.AutoCloseOutputStream(ends[1])) {
                    out.write(173); out.flush();
                    return descriptor(read.getFd());
                }
            }
            case "shared": {
                try (SharedMemory m = SharedMemory.create("d12-owned", 4096)) {
                    ByteBuffer v = m.mapReadWrite();
                    try {
                        v.put(17, (byte)0x39);
                        v.put(3997, (byte)0xad);
                        return shared(m);
                    } finally { SharedMemory.unmap(v); }
                }
            }
            default: throw new IllegalArgumentException(name);
        }
    }
}
