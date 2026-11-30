import com.dabomstew.pkrandom.*;
import com.dabomstew.pkrandom.pokemon.ExpCurve;
import com.dabomstew.pkrandom.romhandlers.*;
import java.io.*;
import java.nio.file.*;
import java.util.*;

public class DswtRandomizer {
    private static boolean[] choice(Enum<?> selected) {
        boolean[] choices = new boolean[selected.getDeclaringClass().getEnumConstants().length];
        choices[selected.ordinal()] = true;
        return choices;
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 4) throw new IllegalArgumentException("Expected input, output, seed and settings");
        String input = args[0];
        long seed = Long.parseLong(args[2]);
        Settings settings = new Settings();
        settings.setSelectedEXPCurve(ExpCurve.MEDIUM_FAST);
        for (int i = 3; i < args.length; i++) {
            switch (args[i]) {
                case "starters": settings.setStartersMod(choice(Settings.StartersMod.COMPLETELY_RANDOM)); break;
                case "trainers": settings.setTrainersMod(choice(Settings.TrainersMod.RANDOM)); break;
                case "wild":
                    settings.setWildPokemonMod(choice(Settings.WildPokemonMod.RANDOM));
                    settings.setUseTimeBasedEncounters(true);
                    break;
                case "static": settings.setStaticPokemonMod(choice(Settings.StaticPokemonMod.COMPLETELY_RANDOM)); break;
                case "evolutions": settings.setChangeImpossibleEvolutions(true); break;
                default: throw new IllegalArgumentException("Unknown setting: " + args[i]);
            }
        }
        settings.setRivalCarriesStarterThroughout(settings.getStartersMod() != Settings.StartersMod.UNCHANGED
                && settings.getTrainersMod() != Settings.TrainersMod.UNCHANGED);
        byte[] header;
        try (InputStream stream = Files.newInputStream(Path.of(input))) {
            header = stream.readNBytes(32);
        }
        if (header.length != 32) throw new IOException("Incomplete DS header");
        String revision = new String(header, 12, 4, java.nio.charset.StandardCharsets.US_ASCII) + " " + header[30];
        try (Scanner revisions = new Scanner(DswtRandomizer.class.getResourceAsStream("/cartridges.txt"), "UTF-8")) {
            if (revisions.findAll("(?m)^" + java.util.regex.Pattern.quote(revision) + "$").findAny().isEmpty())
                throw new IOException("Unsupported DSWT cartridge revision");
        }
        for (RomHandler.Factory factory : new RomHandler.Factory[]{new Gen4RomHandler.Factory(), new Gen5RomHandler.Factory()}) {
            if (!factory.isLoadable(input)) continue;
            RomHandler handler = factory.create(RandomSource.instance());
            if (!handler.loadRom(input)) throw new IOException("Cannot load patched ROM");
            settings.setRomName(handler.getROMName());
            settings.setCustomNames(FileFunctions.getCustomNames());
            settings.tweakForRom(handler);
            ResourceBundle messages = ResourceBundle.getBundle("com/dabomstew/pkrandom/newgui/Bundle");
            Files.createFile(Path.of(args[1]));
            try {
                new Randomizer(settings, handler, messages, false).randomize(args[1], System.out, seed);
            } catch (Exception e) {
                Files.deleteIfExists(Path.of(args[1]));
                throw e;
            }
            return;
        }
        throw new IOException("Unrecognized cartridge");
    }
}
