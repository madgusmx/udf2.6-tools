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
    }

    @Override
    public void close() {
        conn.releaseInterface(intf);
        conn.close();
    }

    private void bulk(UsbEndpoint e, byte[] b, int off, int len) throws IOException {
        while (len > 0) {
            int n = Math.min(len, 16384);
            byte[] chunk = off == 0 && n == b.length ? b : new byte[n];
            if (e == out && chunk != b)
                System.arraycopy(b, off, chunk, 0, n);
            int r = conn.bulkTransfer(e, chunk, n, TIMEOUT_MS);
            if (r < 0)
                throw new IOException("USB transfer failed");
            if (e == in && chunk != b)
                System.arraycopy(chunk, 0, b, off, r);
            off += r;
            len -= r;
            if (e == in && r < n)
                break;                                   /* a short read: the drive sent less */
        }
    }

    /** CDB to the drive; DATA is read (IN) or written; returns how many bytes moved. */
    public int command(byte[] cdb, byte[] data, int len, boolean dataIn) throws IOException {
        ByteBuffer cbw = ByteBuffer.allocate(31).order(ByteOrder.LITTLE_ENDIAN);
        int t = tag++;
        cbw.putInt(CBW_SIGNATURE).putInt(t).putInt(len)
           .put((byte) (dataIn ? 0x80 : 0)).put((byte) 0).put((byte) cdb.length).put(cdb);
        bulk(out, cbw.array(), 0, 31);
        if (len > 0) {
            if (dataIn)
                bulk(in, data, 0, len);
            else
                bulk(out, data, 0, len);
        }
        byte[] csw = new byte[13];
        bulk(in, csw, 0, 13);
        ByteBuffer c = ByteBuffer.wrap(csw).order(ByteOrder.LITTLE_ENDIAN);
        if (c.getInt(0) != CSW_SIGNATURE || c.getInt(4) != t)
            throw new IOException("bad CSW");
        int residue = c.getInt(8), status = csw[12];
        if (status == 1) {
            byte[] s = new byte[18];
            byte[] rs = { 0x03, 0, 0, 0, 18, 0 };
            command(rs, s, 18, true);
            throw new CheckCondition(cdb[0] & 0xFF, s[2] & 0x0F, s[12] & 0xFF, s[13] & 0xFF);
        }
        if (status != 0)
            throw new IOException("phase error");
        return len - residue;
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
