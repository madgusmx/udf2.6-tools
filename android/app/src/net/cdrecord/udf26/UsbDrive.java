package net.cdrecord.udf26;

import android.hardware.usb.UsbConstants;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbEndpoint;
import android.hardware.usb.UsbInterface;
import android.hardware.usb.UsbManager;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * An optical drive on USB, spoken to directly: USB mass storage, bulk-only
 * transport (a CBW, the data, a CSW), carrying SCSI/MMC commands. No root and
 * no kernel driver are needed: Android only lends the USB interface.
 */
public final class UsbDrive implements AutoCloseable {
    /** A SCSI command that ended with CHECK CONDITION: its sense data. */
    public static final class CheckCondition extends IOException {
        public final int key, asc, ascq;

        CheckCondition(int op, int key, int asc, int ascq) {
            super(String.format("command %02Xh: sense %X/%02X/%02X", op, key, asc, ascq));
            this.key = key;
            this.asc = asc;
            this.ascq = ascq;
        }
    }

    private static final int CBW_SIGNATURE = 0x43425355, CSW_SIGNATURE = 0x53425355;
    private static final int TIMEOUT_MS = 30000;

    private final UsbDeviceConnection conn;
    private final UsbInterface intf;
    private final UsbEndpoint in, out;
    private int tag = 1;

    /** The first bulk-only mass storage interface of DEVICE (null: none). */
    public static UsbInterface massStorage(UsbDevice device) {
        for (int i = 0; i < device.getInterfaceCount(); i++) {
            UsbInterface f = device.getInterface(i);
            if (f.getInterfaceClass() == UsbConstants.USB_CLASS_MASS_STORAGE
                    && f.getInterfaceProtocol() == 0x50)          /* bulk-only */
                return f;
        }
        return null;
    }

    public UsbDrive(UsbManager manager, UsbDevice device) throws IOException {
        intf = massStorage(device);
        if (intf == null)
            throw new IOException("not a USB mass storage device");
        UsbEndpoint bi = null, bo = null;
        for (int i = 0; i < intf.getEndpointCount(); i++) {
            UsbEndpoint e = intf.getEndpoint(i);
            if (e.getType() != UsbConstants.USB_ENDPOINT_XFER_BULK)
                continue;
            if (e.getDirection() == UsbConstants.USB_DIR_IN)
                bi = e;
            else
                bo = e;
        }
        if (bi == null || bo == null)
            throw new IOException("no bulk endpoints");
        in = bi;
        out = bo;
        conn = manager.openDevice(device);
        if (conn == null)
            throw new IOException("cannot open the device (permission?)");
        if (!conn.claimInterface(intf, true)) {   /* true: take it from a kernel driver */
            conn.close();
            throw new IOException("cannot claim the interface");
        }
        drain();
    }

    /** What an earlier user left in the pipe (a process killed mid-command): read and dropped. */
    private void drain() {
        byte[] b = new byte[16384];
        for (int i = 0; i < 256 && conn.bulkTransfer(in, b, b.length, 200) > 0; i++)
            ;
        resetRecovery();
    }

    @Override
    public void close() {
        conn.releaseInterface(intf);
        conn.close();
    }

    private void bulk(UsbEndpoint e, byte[] b, int off, int len, int timeout) throws IOException {
        while (len > 0) {
            /* Before Android 9, at most 16 KB a call (each one a round trip of its own); from 9
             * on, the whole transfer in one: the kernel queues its pieces back to back. */
            int n = Math.min(len, android.os.Build.VERSION.SDK_INT >= 28 ? 1 << 20 : 16384);
            int r = conn.bulkTransfer(e, b, off, n, timeout);
            if (r < 0)
                throw new IOException("USB transfer failed");
            off += r;
            len -= r;
            if (e == in && r < n)
                break;                                   /* a short read: the drive sent less */
        }
    }

    /** CDB to the drive; DATA is read (IN) or written; returns how many bytes moved. */
    public int command(byte[] cdb, byte[] data, int len, boolean dataIn) throws IOException {
        return command(cdb, data, len, dataIn, TIMEOUT_MS);
    }

    public synchronized int command(byte[] cdb, byte[] data, int len, boolean dataIn, int timeout)
            throws IOException {
        ByteBuffer cbw = ByteBuffer.allocate(31).order(ByteOrder.LITTLE_ENDIAN);
        int t = tag++;
        cbw.putInt(CBW_SIGNATURE).putInt(t).putInt(len)
           .put((byte) (dataIn ? 0x80 : 0)).put((byte) 0).put((byte) cdb.length).put(cdb);
        try {
            bulk(out, cbw.array(), 0, 31, TIMEOUT_MS);
        } catch (IOException e) {
            resetRecovery();                         /* the drive did not take the command */
            bulk(out, cbw.array(), 0, 31, TIMEOUT_MS);
        }
        if (len > 0) {
            try {
                bulk(dataIn ? in : out, data, 0, len, timeout);
            } catch (IOException e) {
                clearHalt(dataIn ? in : out);        /* the drive stalled the data: its status follows */
            }
        }
        byte[] csw = new byte[13];
        try {
            bulk(in, csw, 0, 13, timeout);
        } catch (IOException e) {
            clearHalt(in);
            try {
                bulk(in, csw, 0, 13, timeout);
            } catch (IOException again) {
                resetRecovery();
                throw again;
            }
        }
        ByteBuffer c = ByteBuffer.wrap(csw).order(ByteOrder.LITTLE_ENDIAN);
        for (int stale = 0; stale < 4 && c.getInt(0) == CSW_SIGNATURE && c.getInt(4) != t; stale++) {
            bulk(in, csw, 0, 13, timeout);           /* the status of an earlier command: the next one */
            c = ByteBuffer.wrap(csw).order(ByteOrder.LITTLE_ENDIAN);
        }
        if (c.getInt(0) != CSW_SIGNATURE || c.getInt(4) != t) {
            resetRecovery();
            throw new IOException("bad CSW");
        }
        int residue = c.getInt(8), status = csw[12];
        if (status == 1) {
            byte[] s = new byte[18];
            byte[] rs = { 0x03, 0, 0, 0, 18, 0 };
            command(rs, s, 18, true, TIMEOUT_MS);
            throw new CheckCondition(cdb[0] & 0xFF, s[2] & 0x0F, s[12] & 0xFF, s[13] & 0xFF);
        }
        if (status != 0) {
            resetRecovery();                         /* phase error */
            throw new IOException("phase error");
        }
        return len - residue;
    }

    /** CLEAR_FEATURE(ENDPOINT_HALT) on E. */
    private void clearHalt(UsbEndpoint e) {
        conn.controlTransfer(0x02, 0x01, 0, e.getAddress(), null, 0, TIMEOUT_MS);
    }

    /** Bulk-Only Mass Storage Reset, then both endpoints cleared: the drive waits for a new CBW. */
    private void resetRecovery() {
        conn.controlTransfer(0x21, 0xFF, 0, intf.getId(), null, 0, TIMEOUT_MS);
        clearHalt(in);
        clearHalt(out);
    }

    /**
     * For the engine (udf26_jni.c): DIR 0 no data, 1 from the drive, 2 to it.
     * Returns 0, -5 (EIO: SENSE holds key, ASC, ASCQ) or -19 (ENODEV: the drive is gone).
     */
    /* (tests) per opcode: commands, bytes, nanoseconds; see stats() */
    private static final long[][] stat = new long[256][3];
    private static long engineNs, lastEnd;

    /** What the engine asked of the drives since the last call, a line per opcode; then cleared. */
    public static synchronized String stats() {
        StringBuilder b = new StringBuilder();
        long all = 0;
        for (int i = 0; i < 256; i++) {
            if (stat[i][0] == 0)
                continue;
            all += stat[i][2];
            b.append(String.format("%02Xh: %d commands, %.1f MB, %.2f s, %.2f ms each, %d KB each; ", i, stat[i][0],
                                   stat[i][1] / 1e6, stat[i][2] / 1e9, stat[i][2] / 1e6 / stat[i][0],
                                   stat[i][1] / 1024 / stat[i][0]));
            stat[i][0] = stat[i][1] = stat[i][2] = 0;
        }
        b.append(String.format("in USB %.2f s, between commands %.2f s", all / 1e9, engineNs / 1e9));
        if (!senses.isEmpty())
            b.append("; refused: ").append(senses);
        senses.clear();
        engineNs = 0;
        lastEnd = 0;
        return b.toString();
    }

    private static final java.util.TreeMap<String, Integer> senses = new java.util.TreeMap<>();

    private static synchronized void senseCount(int op, int key, int asc, int ascq) {
        senses.merge(String.format("%02Xh %X/%02X/%02X", op, key, asc, ascq), 1, Integer::sum);
    }

    private static synchronized void count(int op, int len, long t0, long t1) {
        stat[op][0]++;
        stat[op][1] += len;
        stat[op][2] += t1 - t0;
        if (lastEnd != 0)
            engineNs += t0 - lastEnd;
        lastEnd = t1;
    }

    public int scsi(byte[] cdb, byte[] data, int len, int dir, int timeoutMs, byte[] sense) {
        long t0 = System.nanoTime();
        try {
            command(cdb, data, dir == 0 ? 0 : len, dir != 2, Math.max(timeoutMs, 1000));
            count(cdb[0] & 0xFF, dir == 0 ? 0 : len, t0, System.nanoTime());
            return 0;
        } catch (CheckCondition e) {
            senseCount(cdb[0] & 0xFF, e.key, e.asc, e.ascq);
            sense[0] = (byte) e.key;
            sense[1] = (byte) e.asc;
            sense[2] = (byte) e.ascq;
            return -5;
        } catch (IOException e) {
            android.util.Log.w("udf26", String.format("command %02Xh (%d bytes): %s", cdb[0] & 0xFF, len, e.getMessage()));
            return -19;
        }
    }

    public String inquiry() throws IOException {
        byte[] b = new byte[36];
        command(new byte[] { 0x12, 0, 0, 0, 36, 0 }, b, 36, true);
        return new String(b, 8, 28, "US-ASCII").replaceAll(" +", " ").trim();
    }

    /** The current profile (GET CONFIGURATION), e.g. 0x43 BD-RE; 0: no disc. */
    public int profile() throws IOException {
        byte[] b = new byte[8];
        command(new byte[] { 0x46, 0, 0, 0, 0, 0, 0, 0, 8, 0 }, b, 8, true);
        return (b[6] & 0xFF) << 8 | (b[7] & 0xFF);
    }

    /** READ CAPACITY: { last block, block size }. */
    public long[] capacity() throws IOException {
        byte[] b = new byte[8];
        command(new byte[] { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, b, 8, true);
        ByteBuffer c = ByteBuffer.wrap(b);
        return new long[] { c.getInt(0) & 0xFFFFFFFFL, c.getInt(4) & 0xFFFFFFFFL };
    }

    /** TEST UNIT READY; true: a disc is there and ready. */
    public boolean ready() throws IOException {
        try {
            command(new byte[] { 0, 0, 0, 0, 0, 0 }, null, 0, true);
            return true;
        } catch (CheckCondition e) {
            return false;
        }
    }

    /** READ(10) of COUNT blocks of 2048 bytes from LBA. */
    public byte[] read(long lba, int count) throws IOException {
        byte[] b = new byte[count * 2048];
        byte[] cdb = { 0x28, 0, (byte) (lba >> 24), (byte) (lba >> 16), (byte) (lba >> 8), (byte) lba,
                       0, (byte) (count >> 8), (byte) count, 0 };
        command(cdb, b, b.length, true);
        return b;
    }

    public static String profileName(int p) {
        switch (p) {
            case 0x00: return "no disc";
            case 0x08: return "CD-ROM";
            case 0x09: return "CD-R";
            case 0x0A: return "CD-RW";
            case 0x10: return "DVD-ROM";
            case 0x11: return "DVD-R";
            case 0x12: return "DVD-RAM";
            case 0x13: return "DVD-RW (restricted overwrite)";
            case 0x14: return "DVD-RW (sequential)";
            case 0x15: case 0x16: return "DVD-R DL";
            case 0x1A: return "DVD+RW";
            case 0x1B: return "DVD+R";
            case 0x2A: return "DVD+RW DL";
            case 0x2B: return "DVD+R DL";
            case 0x40: return "BD-ROM";
            case 0x41: return "BD-R (SRM)";
            case 0x42: return "BD-R (RRM)";
            case 0x43: return "BD-RE";
            default: return String.format("profile %04Xh", p);
        }
    }
}
