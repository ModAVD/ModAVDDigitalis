// SPDX-License-Identifier: Apache-2.0
package org.modavd.digitalis.testapp;

import android.app.Activity;
import android.os.Bundle;
import android.util.Log;
import android.widget.TextView;

public final class MainActivity extends Activity {
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        String result = "ready:" + Probe.nativeApp(35);
        TextView view = new TextView(this);
        view.setText(result);
        setContentView(view);
        Log.i("DigitalisProbe", result);
    }
}

