// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.concurrent.BlockingQueue;

/**
 * One ordered run of panel packets, encoded without Android framework types so its wire format
 * and writer coalescing can be tested on a host JVM. Touch history is never sampled or dropped.
 */
final class PanelPacketBatch {
    static final int TIME = 0x4D544449;   // 'IDTM'
    static final int TOUCH = 0x43544449;  // 'IDTC'
    private static final int MAX_DRAIN = 64;

    private final ByteArrayOutputStream bytes = new ByteArrayOutputStream(512);
    private long at;
    private boolean hasTime;

    /** Adds a touch and its timestamp where it differs from the sample before it. */
    void touch(long nanos, int finger, int phase, float x, float y) {
        if (!hasTime || nanos != at) {
            at = nanos;
            hasTime = true;
            word(TIME);
            longword(nanos);
            longword(0);
        }
        word(TOUCH);
        word(finger);
        word(phase);
        word(Float.floatToRawIntBits(x));
        word(Float.floatToRawIntBits(y));
    }

    boolean isEmpty() {
        return bytes.size() == 0;
    }

    long lastTime() {
        return at;
    }

    byte[] toByteArray() {
        return bytes.toByteArray();
    }

    /** A packet tied to the connection that was current when it was queued. */
    static final class Envelope {
        final long generation;
        final byte[] packet;

        Envelope(long generation, byte[] packet) {
            this.generation = generation;
            this.packet = packet;
        }
    }

    /**
     * Drains only the current connection's already-ready packets; never waits to fill a batch.
     * A packet queued for a newer connection stays at the head for the next pass. Single consumer:
     * no other thread removes elements between peek() and poll().
     */
    static void drainGeneration(BlockingQueue<Envelope> queue, long generation, ArrayList<byte[]> drained) {
        drained.clear();
        for (int i = 0; i < MAX_DRAIN; ++i) {
            Envelope next = queue.peek();
            if (next == null || next.generation != generation) break;
            queue.poll();
            drained.add(next.packet);
        }
    }

    /** Writes the first packet and an already-drained run behind it as one ordered stream. */
    static void writePackets(OutputStream out, byte[] first, ArrayList<byte[]> drained,
                             ByteArrayOutputStream scratch) throws IOException {
        scratch.reset();
        scratch.write(first, 0, first.length);
        for (byte[] packet : drained) scratch.write(packet, 0, packet.length);
        scratch.writeTo(out);
        out.flush();
    }

    private void word(int v) {
        bytes.write(v);
        bytes.write(v >>> 8);
        bytes.write(v >>> 16);
        bytes.write(v >>> 24);
    }

    private void longword(long v) {
        word((int) v);
        word((int) (v >>> 32));
    }
}
