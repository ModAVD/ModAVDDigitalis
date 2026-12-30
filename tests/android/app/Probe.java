// SPDX-License-Identifier: Apache-2.0
package org.modavd.digitalis.testapp;

final class Probe {
    static { System.loadLibrary("probe"); }
    private static volatile int hits;
    private static volatile String seen;
    private static String objectInput;
    private static synchronized void record(String value) {
        hits++;
        seen = value;
    }
    private static String result(String value) {
        return value + "|" + hits + "|" + seen;
    }
    private static native boolean nativeBoolean(boolean x);
    public static boolean cbBoolean(boolean x) {
        record(Boolean.toString(x)); return !x;
    }
    private static native byte nativeByte(byte x);
    public static byte cbByte(byte x) {
        record(Byte.toString(x)); return (byte)(x + 17);
    }
    private static native char nativeChar(char x);
    public static char cbChar(char x) {
        record(Integer.toHexString(x)); return (char)(x ^ 0x1234);
    }
    private static native short nativeShort(short x);
    public static short cbShort(short x) {
        record(Short.toString(x)); return (short)(x + 1234);
    }
    private static native int nativeInt(int x);
    public static int cbInt(int x) {
        record(Integer.toHexString(x)); return x ^ 0x22113344;
    }
    private static native long nativeLong(long x);
    public static long cbLong(long x) {
        record(Long.toHexString(x)); return x ^ 0x1111111122222222L;
    }
    private static native float nativeFloat(float x);
    public static float cbFloat(float x) {
        record(Integer.toHexString(Float.floatToRawIntBits(x))); return 4.0f * x + 0.5f;
    }
    private static native double nativeDouble(double x);
    public static double cbDouble(double x) {
        record(Long.toHexString(Double.doubleToRawLongBits(x))); return -8.0 * x + 0.5;
    }
    private static native String nativeObject(String x);
    public static String cbObject(String x) {
        record((x == objectInput) + ":" + x);
        return x + "|java";
    }
    private static native void nativeVoid(int x);
    public static void cbVoid(int x) { record(Integer.toHexString(x)); }

    private static native long nativeStack(long l0, double d0, long l1, double d1, long l2, double d2, long l3, double d3, long l4, double d4, long l5, double d5, long l6, double d6, long l7, double d7, long l8, double d8, long l9, double d9);
    public static long cbStack(long l0, double d0, long l1, double d1, long l2, double d2, long l3, double d3, long l4, double d4, long l5, double d5, long l6, double d6, long l7, double d7, long l8, double d8, long l9, double d9) {
        long sum = (1L*l0 + 17L*(long)(d0*4)) +
                    (2L*l1 + 18L*(long)(d1*4)) +
                    (3L*l2 + 19L*(long)(d2*4)) +
                    (4L*l3 + 20L*(long)(d3*4)) +
                    (5L*l4 + 21L*(long)(d4*4)) +
                    (6L*l5 + 22L*(long)(d5*4)) +
                    (7L*l6 + 23L*(long)(d6*4)) +
                    (8L*l7 + 24L*(long)(d7*4)) +
                    (9L*l8 + 25L*(long)(d8*4)) +
                    (10L*l9 + 26L*(long)(d9*4));
        record(Long.toString(sum));
        return sum;
    }

    private static native long nativeMixedStack(int i0, float f0, short s1, double d1, byte b2, float f2, boolean z3, double d3, long l4, float f4, int i5, double d5, short s6, float f6, byte b7, double d7, boolean z8, float f8, int i9, double d9);
    public static long cbMixedStack(int i0, float f0, short s1, double d1, byte b2, float f2, boolean z3, double d3, long l4, float f4, int i5, double d5, short s6, float f6, byte b7, double d7, boolean z8, float f8, int i9, double d9) {
        long sum = i0 + 17L*(long)(f0*4) +
                   2L*s1 + 18L*(long)(d1*4) +
                   3L*b2 + 19L*(long)(f2*4) +
                   4L*(z3 ? 1 : 0) + 20L*(long)(d3*4) +
                   5L*l4 + 21L*(long)(f4*4) +
                   6L*i5 + 22L*(long)(d5*4) +
                   7L*s6 + 23L*(long)(f6*4) +
                   8L*b7 + 24L*(long)(d7*4) +
                   9L*(z8 ? 1 : 0) + 25L*(long)(f8*4) +
                   10L*i9 + 26L*(long)(d9*4);
        record(Long.toString(sum));
        return sum;
    }
    private static native long registeredCalc(long x);
    private static native String nativeAttach();
    public static int cbAttach(int x) { record(Integer.toString(x)); return x + 7; }

    private static native void nativeException();
    public static void cbThrow() {
        record("java-threw");
        throw new IllegalArgumentException("probe-from-java");
    }

    private static native String nativeOneShotFault();

    static native int nativeApp(int input);

    static String run(String name) {
        hits = 0;
        seen = "";
        switch (name) {
            case "boolean":
                String first = result(Boolean.toString(nativeBoolean(true)));
                return first + ";" + result(Boolean.toString(nativeBoolean(false)));
            case "byte": return result(Byte.toString(nativeByte((byte)-101)));
            case "char": return result(Integer.toHexString(nativeChar((char)0x9abc)));
            case "short": return result(Short.toString(nativeShort((short)-30000)));
            case "int": return result(Integer.toHexString(nativeInt(0x12345678)));
            case "long": return result(Long.toHexString(nativeLong(0x123456789abcdef0L)));
            case "float": return result(Integer.toHexString(Float.floatToRawIntBits(nativeFloat(-1.25f))));
            case "double": return result(Long.toHexString(Double.doubleToRawLongBits(nativeDouble(1.125))));
            case "object":
                objectInput = new String("arm64-\u4e2d");
                return result(nativeObject(objectInput));
            case "void":
                nativeVoid(0x12345678);
                return result("void");
            case "stack-args":
                String wide = result(Long.toString(nativeStack(101L, 1.25, 201L, 2.50, 301L, 3.75, 401L, 5.00, 501L, 6.25, 601L, 7.50, 701L, 8.75, 801L, 10.00, 901L, 11.25, 1001L, 12.50)));
                hits = 0;
                seen = "";
                String mixed = result(Long.toString(nativeMixedStack(101, 1.25f, (short)-202, -2.50, (byte)103, 3.75f, true, -5.00, 105L, 6.25f, -106, -7.50, (short)107, 8.75f, (byte)-108, -10.00, false, 11.25f, -110, -12.50)));
                return wide + ";" + mixed;
            case "register-natives":
                return Long.toHexString(registeredCalc(0x1020304050607080L));
            case "attach":
                return result(nativeAttach());
            case "one-shot-fault": return nativeOneShotFault();
            case "exception":
                try {
                    nativeException();
                    return result("missing-exception");
                } catch (RuntimeException e) {
                    return result(e.getClass().getName() + ":" + e.getMessage());
                }
            default: throw new IllegalArgumentException("unknown case " + name);
        }
    }
}

