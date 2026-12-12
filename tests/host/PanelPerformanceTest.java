// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.concurrent.LinkedBlockingQueue;

/** Host JVM tests for lossless touch batching, socket-write coalescing, and refresh pacing. */
public final class PanelPerformanceTest {
    private static int failures;

    private static void check(boolean condition, String message) {
        if (!condition) {
            System.err.println("FAIL: " + message);
            ++failures;
        }
    }

    private static void touchWirePreservesEverySample() {
        PanelPacketBatch batch = new PanelPacketBatch();
        long[] times = {1000000L, 1016000L, 1032000L};
        for (int h = 0; h < times.length; ++h) {
            batch.touch(times[h], 0, 1, h / 10f, 0.25f);
            batch.touch(times[h], 1, 1, h / 20f, 0.75f);
        }
        check(batch.lastTime() == times[2], "batch reports its final timestamp");
        byte[] wire = batch.toByteArray();
        check(wire.length == 3 * 20 + 6 * 20, "one TIME per sample time, one TOUCH per finger");
        ByteBuffer in = ByteBuffer.wrap(wire).order(ByteOrder.LITTLE_ENDIAN);
        long at = -1;
        int timeRecords = 0, touchRecords = 0;
        while (in.hasRemaining()) {
            int magic = in.getInt();
            if (magic == PanelPacketBatch.TIME) {
                at = in.getLong();
                check(in.getLong() == 0, "TIME reserved word is zero");
                check(at == times[timeRecords], "TIME records keep historical order");
                ++timeRecords;
            } else {
                check(magic == PanelPacketBatch.TOUCH, "only TIME and TOUCH are emitted");
                int finger = in.getInt(), phase = in.getInt();
                float x = in.getFloat(), y = in.getFloat();
                check(phase == 1 && finger == touchRecords % 2, "finger and phase order survive");
                check(at == times[touchRecords / 2], "each finger inherits its sample's timestamp");
                check(x == (touchRecords / 2) / (finger == 0 ? 10f : 20f), "X is not resampled");
                check(y == (finger == 0 ? 0.25f : 0.75f), "Y is not resampled");
                ++touchRecords;
            }
        }
        check(timeRecords == 3 && touchRecords == 6, "every historical sample arrives exactly once");
    }

    private static final class CountingStream extends OutputStream {
        final ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        int writes, flushes;

        @Override public void write(int b) { bytes.write(b); ++writes; }
        @Override public void write(byte[] b, int off, int len) { bytes.write(b, off, len); ++writes; }
        @Override public void flush() { ++flushes; }
    }

    private static byte[] packet(int sequence) {
        return ByteBuffer.allocate(20).order(ByteOrder.LITTLE_ENDIAN)
                .putInt(PanelPacketBatch.TOUCH).putInt(sequence).array();
    }

    private static int sequenceOf(byte[] record) {
        return ByteBuffer.wrap(record, 4, 4).order(ByteOrder.LITTLE_ENDIAN).getInt();
    }

    /** Mirrors PanelLink.writeLoop for one pass: take, reject a stale generation, drain, write. */
    private static boolean writePass(LinkedBlockingQueue<PanelPacketBatch.Envelope> queue, long generation,
                                     CountingStream out, ArrayList<byte[]> drained,
                                     ByteArrayOutputStream scratch) throws IOException, InterruptedException {
        PanelPacketBatch.Envelope first = queue.take();
        if (first.generation != generation) return false;
        PanelPacketBatch.drainGeneration(queue, generation, drained);
        PanelPacketBatch.writePackets(out, first.packet, drained, scratch);
        return true;
    }

    private static void writerCoalescesWithoutWaiting() throws IOException, InterruptedException {
        LinkedBlockingQueue<PanelPacketBatch.Envelope> queue = new LinkedBlockingQueue<>();
        ArrayList<byte[]> drained = new ArrayList<>();
        ByteArrayOutputStream scratch = new ByteArrayOutputStream();
        for (int i = 0; i <= 70; ++i) queue.add(new PanelPacketBatch.Envelope(7, packet(i)));
        CountingStream out = new CountingStream();
        check(writePass(queue, 7, out, drained, scratch), "current generation is written");
        check(out.writes == 1 && out.flushes == 1, "65 ready packets take one write and one flush");
        check(queue.size() == 6, "drain bound leaves the remainder ordered for the next pass");
        byte[] first = out.bytes.toByteArray();
        check(first.length == 65 * 20, "first socket write has every drained byte");
        boolean ordered = true;
        for (int i = 0; i < 65; ++i)
            ordered &= sequenceOf(Arrays.copyOfRange(first, i * 20, i * 20 + 20)) == i;
        check(ordered, "coalesced socket write preserves packet order");
        check(writePass(queue, 7, out, drained, scratch), "remainder belongs to the same generation");
        check(queue.isEmpty() && out.writes == 2, "remaining packets need no wait to fill a batch");
        byte[] second = Arrays.copyOfRange(out.bytes.toByteArray(), 65 * 20, 71 * 20);
        check(second.length == 6 * 20 && sequenceOf(second) == 65, "remainder starts where the batch stopped");
        check(sequenceOf(Arrays.copyOfRange(second, 5 * 20, 6 * 20)) == 70, "last packet keeps its place");
    }

    private static void reconnectNeverSendsStalePackets() throws IOException, InterruptedException {
        LinkedBlockingQueue<PanelPacketBatch.Envelope> queue = new LinkedBlockingQueue<>();
        ArrayList<byte[]> drained = new ArrayList<>();
        ByteArrayOutputStream scratch = new ByteArrayOutputStream();
        CountingStream out = new CountingStream();
        // A writer that was descheduled across a reconnect still holds a stale head packet.
        queue.add(new PanelPacketBatch.Envelope(3, packet(30)));
        queue.add(new PanelPacketBatch.Envelope(4, packet(40)));
        queue.add(new PanelPacketBatch.Envelope(4, packet(41)));
        check(!writePass(queue, 4, out, drained, scratch), "stale head is dropped, not sent to the new server");
        check(out.writes == 0, "dropping a stale packet performs no socket write");
        check(queue.size() == 2, "the new connection's head was not consumed with the stale packet");
        check(writePass(queue, 4, out, drained, scratch), "new generation proceeds on the next pass");
        check(queue.isEmpty() && out.writes == 1, "both new-generation packets were coalesced");
        byte[] wire = out.bytes.toByteArray();
        check(sequenceOf(wire) == 40 && sequenceOf(Arrays.copyOfRange(wire, 20, 40)) == 41,
                "new connection receives its own packets in order and none of the old ones");
    }

    private static void rate(float want, float active, float peak, float[] modes, int cap, boolean saver,
                             String message) {
        float got = RefreshRatePolicy.choose(active, peak, modes, cap, saver);
        check(Math.abs(got - want) < 0.01f, message + ": wanted " + want + ", got " + got);
    }

    private static void refreshPolicyHonorsCaps() {
        float[] modes = {60, 90, 120, 165};
        rate(120, 120, 120, modes, RefreshRatePolicy.AUTO, false, "system peak beats advertised 165 Hz");
        rate(165, 165, 0, modes, RefreshRatePolicy.AUTO, false, "unset system peak keeps fastest mode");
        rate(60, 120, 120, modes, 60, false, "explicit 60 Hz selects stable pacing");
        rate(60, 60, 60, modes, 120, false, "user cap cannot override system peak");
        rate(120, 120, 120, modes, RefreshRatePolicy.AUTO, false, "boot ignores active battery saver");
        rate(60, 120, 120, modes, RefreshRatePolicy.AUTO, true, "battery saver caps window request");
        rate(60, 90, 0, new float[]{90, 120}, 60, false, "missing lower mode clamps to requested cap");
        rate(90, 90, 0, new float[0], RefreshRatePolicy.AUTO, false, "active mode is the no-mode fallback");
        rate(119.88f, 120, 119.88f, new float[]{60, 119.88f, 165}, RefreshRatePolicy.AUTO, false,
                "fractional advertised rate has one-Hz tolerance");
    }

    public static void main(String[] args) throws Exception {
        touchWirePreservesEverySample();
        writerCoalescesWithoutWaiting();
        reconnectNeverSendsStalePackets();
        refreshPolicyHonorsCaps();
        if (failures != 0) throw new AssertionError(failures + " panel performance test(s) failed");
        System.out.println("panel packets and refresh policy: all tests pass");
    }
}
