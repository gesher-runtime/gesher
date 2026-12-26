/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package android.os;

import java.util.ArrayList;
import java.util.List;

/**
 * Host boundary: a typed Parcel. Each value keeps its type, so that a read of the wrong
 * type (a wire mismatch between the service and its client) fails the test.
 */
public final class Parcel {
    final List<Object> values = new ArrayList<>();
    private int position;

    private static final class Token {
        final String descriptor;

        Token(String descriptor) {
            this.descriptor = descriptor;
        }
    }

    private static final class Thrown {
        final RuntimeException exception;

        Thrown(RuntimeException exception) {
            this.exception = exception;
        }
    }

    private static final Object NO_EXCEPTION = new Object();
    private static final Object NULL_STRING = new Object();
    private static final Object NULL_BYTES = new Object();

    public static Parcel obtain() {
        return new Parcel();
    }

    public void recycle() {
        values.clear();
        position = 0;
    }

    public void setDataPosition(int position) {
        this.position = position;
    }

    public int dataAvail() {
        return values.size() - position;
    }

    private <T> T next(Class<T> type) {
        if (position >= values.size()) throw new BadParcelableException("read past the end");
        Object v = values.get(position++);
        if (!type.isInstance(v)) {
            throw new BadParcelableException("read " + type.getSimpleName() + ", found "
                    + (v == null ? "null" : v.getClass().getSimpleName()));
        }
        return type.cast(v);
    }

    public void writeInterfaceToken(String descriptor) {
        values.add(new Token(descriptor));
    }

    public void enforceInterface(String descriptor) {
        Token t = next(Token.class);
        if (!t.descriptor.equals(descriptor)) throw new SecurityException("wrong interface");
    }

    public void writeNoException() {
        values.add(NO_EXCEPTION);
    }

    public void writeException(Exception e) {
        values.add(new Thrown((RuntimeException) e));
    }

    public void readException() {
        if (position >= values.size()) throw new BadParcelableException("no reply");
        Object v = values.get(position++);
        if (v instanceof Thrown) throw ((Thrown) v).exception;
        if (v != NO_EXCEPTION) throw new BadParcelableException("not a reply header");
    }

    public void writeInt(int v) { values.add(v); }
    public int readInt() { return next(Integer.class); }
    public void writeLong(long v) { values.add(v); }
    public long readLong() { return next(Long.class); }
    public void writeBoolean(boolean v) { values.add(v); }
    public boolean readBoolean() { return next(Boolean.class); }

    public void writeString(String v) { values.add(v == null ? NULL_STRING : v); }

    public String readString() {
        if (position < values.size() && values.get(position) == NULL_STRING) {
            position++;
            return null;
        }
        return next(String.class);
    }

    public void writeByteArray(byte[] v) { values.add(v == null ? NULL_BYTES : v.clone()); }

    public void writeByteArray(byte[] v, int offset, int length) {
        if (v == null) {
            values.add(NULL_BYTES);
            return;
        }
        byte[] copy = new byte[length];
        System.arraycopy(v, offset, copy, 0, length);
        values.add(copy);
    }

    public byte[] createByteArray() {
        if (position < values.size() && values.get(position) == NULL_BYTES) {
            position++;
            return null;
        }
        return next(byte[].class).clone();
    }

    public void writeStrongBinder(IBinder b) { values.add(b); }

    public IBinder readStrongBinder() {
        if (position >= values.size()) throw new BadParcelableException("read past the end");
        Object v = values.get(position++);
        if (v != null && !(v instanceof IBinder)) throw new BadParcelableException("not a binder");
        return (IBinder) v;
    }

    /**
     * The bytes this parcel would take on the wire, as android.os.Parcel lays its values out
     * (4-byte aligned; a String as UTF-16 with its length and terminator).
     */
    public int dataSize() {
        int size = 0;
        for (Object v : values) {
            if (v instanceof Integer || v instanceof Boolean || v == NO_EXCEPTION
                    || v == NULL_STRING || v == NULL_BYTES) {
                size += 4;
            } else if (v instanceof Long) {
                size += 8;
            } else if (v instanceof String) {
                size += 4 + align(2 * (((String) v).length() + 1));
            } else if (v instanceof byte[]) {
                size += 4 + align(((byte[]) v).length);
            } else if (v instanceof Token) {
                size += 12 + align(2 * (((Token) v).descriptor.length() + 1));
            } else if (v instanceof Thrown) {
                String m = ((Thrown) v).exception.getMessage();
                size += 8 + align(2 * ((m == null ? 0 : m.length()) + 1));
            } else {
                size += 24;  // a binder object
            }
        }
        return size;
    }

    private static int align(int n) {
        return (n + 3) & ~3;
    }

    /** For a test that forges a reply: append a raw value. */
    public void writeRaw(Object v) { values.add(v); }
}
