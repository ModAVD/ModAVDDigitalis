// SPDX-License-Identifier: Apache-2.0
package com.example.ndk_tests;
import android.app.Activity;
import android.app.Instrumentation;
import android.os.Bundle;
import android.util.Base64;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;

public final class CiRunner extends Instrumentation {
    private String name, all;
    @Override public void onCreate(Bundle args) {
        super.onCreate(args);
        name = args.getString("case");
        all = args.getString("tests");
        start();
    }
    private static String encode(byte[] data) {
        return Base64.encodeToString(data, Base64.NO_WRAP);
    }
    @Override public void onStart() {
        Bundle result = new Bundle();
        result.putString("case", name);
        try {
            Path xml = Paths.get(getTargetContext().getCacheDir().getAbsolutePath(), "out.xml");
            Files.deleteIfExists(xml); // test-owned per-process output only
            int code = new NdkTests().runTests(all, name);
            result.putString("native_code", Integer.toString(code));
            if (Files.isRegularFile(xml)) result.putString("xml64", encode(Files.readAllBytes(xml)));
            result.putString("maps64", encode(Files.readAllBytes(Paths.get("/proc/self/maps"))));
            finish(code == 0 ? Activity.RESULT_OK : Activity.RESULT_CANCELED, result);
        } catch (Throwable failure) {
            result.putString("failure", failure.toString());
            finish(Activity.RESULT_CANCELED, result);
        }
    }
}
