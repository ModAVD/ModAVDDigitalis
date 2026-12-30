// SPDX-License-Identifier: Apache-2.0
package org.modavd.digitalis.testapp;

import android.app.Activity;
import android.app.Instrumentation;
import android.os.Bundle;
import android.util.Base64;
import java.nio.charset.StandardCharsets;

public final class ProbeInstrumentation extends Instrumentation {
    private String name;
    @Override public void onCreate(Bundle arguments) {
        super.onCreate(arguments);
        name = arguments.getString("case");
        start();
    }
    @Override public void onStart() {
        Bundle result = new Bundle();
        try {
            String actual = name.startsWith("d12-") ? D12.run(name.substring(4), this) : Probe.run(name);
            result.putString("case", name);
            result.putString("value64", Base64.encodeToString(
                actual.getBytes(StandardCharsets.UTF_8), Base64.NO_WRAP));
            finish(Activity.RESULT_OK, result);
        } catch (Throwable failure) {
            result.putString("case", name);
            result.putString("failure", failure.getClass().getName() + ": " + failure.getMessage());
            finish(Activity.RESULT_CANCELED, result);
        }
    }
}

