package com.dabomstew.pkrandom;

import com.dabomstew.pkrandom.romhandlers.*;
import java.io.*;
import java.nio.file.*;
import java.util.Scanner;

public final class DswtCartridge {
    private DswtCartridge() {}

    public static RomHandler open(String input) throws Exception {
        java.security.MessageDigest digest = java.security.MessageDigest.getInstance("SHA-256");
        byte[] header;
        try (InputStream stream = new java.security.DigestInputStream(Files.newInputStream(Path.of(input)), digest)) {
            header = stream.readNBytes(32);
            stream.transferTo(OutputStream.nullOutputStream());
        }
        if (header.length != 32) throw new IOException("Incomplete DS header");
        String revision = new String(header, 12, 4, java.nio.charset.StandardCharsets.US_ASCII) + " " + header[30];
        String hash = String.format("%064x", new java.math.BigInteger(1, digest.digest()));
        try (Scanner revisions = new Scanner(DswtCartridge.class.getResourceAsStream("/cartridges.txt"), "UTF-8")) {
            if (revisions.useDelimiter("\\R").tokens().noneMatch((revision + " " + hash)::equals))
                throw new IOException("Unsupported DSWT release ROM");
        }
        for (RomHandler.Factory factory : new RomHandler.Factory[]{new Gen4RomHandler.Factory(), new Gen5RomHandler.Factory()}) {
            if (!factory.isLoadable(input)) continue;
            RomHandler handler = factory.create(RandomSource.instance());
            if (!handler.loadRom(input)) throw new IOException("Cannot load patched ROM");
            return handler;
        }
        throw new IOException("Unrecognized cartridge");
    }
}
