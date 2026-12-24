package android.os;

/* (compile-time stand-in for the framework's hidden class; not in the dex) */
public class HwBlob {
	public HwBlob(int size) { throw new RuntimeException("stub"); }
	public final byte getInt8(long offset) { throw new RuntimeException("stub"); }
	public final short getInt16(long offset) { throw new RuntimeException("stub"); }
	public final int getInt32(long offset) { throw new RuntimeException("stub"); }
	public final long getInt64(long offset) { throw new RuntimeException("stub"); }
	public final float getFloat(long offset) { throw new RuntimeException("stub"); }
	public final double getDouble(long offset) { throw new RuntimeException("stub"); }
	public final String getString(long offset) { throw new RuntimeException("stub"); }
	public final void putFloat(long offset, float x) { throw new RuntimeException("stub"); }
	public final void putString(long offset, String x) { throw new RuntimeException("stub"); }
	public final void putInt32(long offset, int x) { throw new RuntimeException("stub"); }
	public final void putInt64(long offset, long x) { throw new RuntimeException("stub"); }
	public final void putBool(long offset, boolean x) { throw new RuntimeException("stub"); }
	public final void putBlob(long offset, HwBlob blob) { throw new RuntimeException("stub"); }
	public final void putNativeHandle(long offset, NativeHandle handle) { throw new RuntimeException("stub"); }
	public final long handle() { throw new RuntimeException("stub"); }
}
