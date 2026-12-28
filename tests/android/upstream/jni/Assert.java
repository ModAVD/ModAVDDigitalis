// SPDX-License-Identifier: Apache-2.0
// Minimal assertion recorder used with the unmodified upstream JniTests.java.
// This adapter retains the exact expected/actual values, and throws on failure.
package org.junit;
import org.json.JSONArray;
import org.json.JSONObject;
public final class Assert {
    private static JSONArray values = new JSONArray();
    public static void reset() { values = new JSONArray(); }
    public static String receipt() { return values.toString(); }
    private static void record(Object expected, Object actual) {
        try {
            JSONObject pair = new JSONObject();
            pair.put("expected", expected);
            pair.put("actual", actual);
            values.put(pair);
        } catch (Exception e) { throw new AssertionError(e); }
        if (!expected.equals(actual))
            throw new AssertionError("expected " + expected + ", got " + actual);
    }
    public static void assertEquals(int expected, int actual) { record(expected, actual); }
    public static void assertTrue(boolean actual) { record(true, actual); }
}
