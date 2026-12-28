// SPDX-License-Identifier: Apache-2.0
package com.berberis.jnitests;
import android.app.Activity;
import android.app.Instrumentation;
import android.os.Bundle;
import android.util.Base64;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.Collections;
import org.junit.Assert;
import org.junit.Test;
import org.json.JSONArray;

public final class CiRunner extends Instrumentation {
    private String name;
    @Override public void onCreate(Bundle args) {
        super.onCreate(args);
        name = args.getString("case");
        start();
    }
    private static String encode(String data) {
        return Base64.encodeToString(data.getBytes(StandardCharsets.UTF_8), Base64.NO_WRAP);
    }
    @Override public void onStart() {
        Bundle result = new Bundle();
        result.putString("case", name);
        try {
            Assert.reset();
            ArrayList<String> tests = new ArrayList<>();
            for (Method method : JniTests.class.getDeclaredMethods())
                if (method.isAnnotationPresent(Test.class)) tests.add(method.getName());
            Collections.sort(tests);
            result.putString("cases64", encode(new JSONArray(tests).toString()));
            if (!tests.contains(name)) throw new IllegalArgumentException("Unknown test " + name);
            JniTests.class.getDeclaredMethod(name).invoke(new JniTests());
            result.putString("assertions64", encode(Assert.receipt()));
            result.putString("maps64", encode(new String(Files.readAllBytes(Paths.get("/proc/self/maps")), StandardCharsets.UTF_8)));
            finish(Activity.RESULT_OK, result);
        } catch (Throwable failure) {
            result.putString("assertions64", encode(Assert.receipt()));
            result.putString("failure", failure.toString() + ": " + failure.getCause());
            finish(Activity.RESULT_CANCELED, result);
        }
    }
}
