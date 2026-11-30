import com.uprfvx.romio.constants.Gen4Constants;
import com.uprfvx.romio.constants.Gen5Constants;
import com.uprfvx.romio.newnds.NDSRom;
import com.uprfvx.romio.romhandlers.*;

import java.util.Arrays;
import java.util.HexFormat;

/** Check every battle and overworld HM restriction site in a launcher export. */
class ReadForgettableHMs {
    public static void main(String[] args) throws Exception {
        String input = args[0];
        boolean enabled = Boolean.parseBoolean(args[1]);
        boolean gen4 = new Gen4RomHandler.Factory().isLoadable(input);
        RomHandler handler = gen4 ? new Gen4RomHandler.Factory().create() : new Gen5RomHandler.Factory().create();
        if (!handler.loadRom(input)) throw new IllegalArgumentException("Cannot load test cartridge");
        NDSRom rom = new NDSRom(input);
        try {
            byte[] arm9 = rom.getARM9();
            if (handler instanceof Gen4RomHandler game) {
                var entry = game.getRomEntry();
                int overlay = switch (entry.getRomType()) {
                    case Gen4Constants.Type_DP -> 9;
                    case Gen4Constants.Type_Plat -> 13;
                    case Gen4Constants.Type_HGSS -> 8;
                    default -> throw new IllegalArgumentException("Unknown Gen IV game");
                };
                int[] offsets = entry.getArrayValue("HMMovesForgettableFunctionOffsets");
                if (offsets.length != (overlay == 8 ? 3 : 2)) throw new AssertionError("Missing HM restriction site");
                byte[] expected = HexFormat.of().parseHex("c0460020");
                for (int i = 0; i < offsets.length; i++) {
                    check(i == 0 ? rom.getOverlay(overlay) : arm9, offsets[i], expected, enabled);
                }
            } else {
                var entry = ((Gen5RomHandler)handler).getRomEntry();
                String code = enabled ? Gen5Constants.hmsForgettableAfter : Gen5Constants.hmsForgettableBefore;
                check(arm9, entry.getIntValue("HMMovesForgettableFunctionOffset"),
                        HexFormat.of().parseHex(code.replace(" ", "")), true);
            }
        } finally {
            rom.closeROM();
        }
    }

    private static void check(byte[] data, int position, byte[] expected, boolean shouldMatch) {
        if (position <= 0 || Arrays.equals(data, position, position + expected.length, expected, 0, expected.length) != shouldMatch)
            throw new AssertionError("Unexpected HM instructions at " + Integer.toHexString(position));
    }
}
