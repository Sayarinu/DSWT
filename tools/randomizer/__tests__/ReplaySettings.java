import com.dabomstew.pkrandom.FileFunctions;
import com.dabomstew.pkrandom.RandomSource;
import com.dabomstew.pkrandom.Randomizer;
import com.dabomstew.pkrandom.Settings;
import com.dabomstew.pkrandom.romhandlers.Gen4RomHandler;
import com.dabomstew.pkrandom.romhandlers.Gen5RomHandler;
import com.dabomstew.pkrandom.romhandlers.RomHandler;

import java.io.FileInputStream;
import java.io.OutputStream;
import java.io.PrintStream;
import java.util.ResourceBundle;

public class ReplaySettings {
    public static void main(String[] args) throws Exception {
        String input = args[0];
        RomHandler.Factory[] factories = {new Gen4RomHandler.Factory(), new Gen5RomHandler.Factory()};
        for (RomHandler.Factory factory : factories) {
            if (!factory.isLoadable(input)) continue;
            RomHandler handler = factory.create(RandomSource.instance());
            if (!handler.loadRom(input)) throw new IllegalArgumentException("Cannot load test cartridge");
            try (FileInputStream file = new FileInputStream(args[2]);
                 PrintStream log = new PrintStream(OutputStream.nullOutputStream())) {
                Settings settings = Settings.read(file);
                settings.setCustomNames(FileFunctions.getCustomNames());
                settings.tweakForRom(handler);
                ResourceBundle labels = ResourceBundle.getBundle("com/dabomstew/pkrandom/newgui/Bundle");
                int check = new Randomizer(settings, handler, labels, false)
                        .randomize(args[1], log, Long.parseLong(args[3]));
                System.out.printf("Check value %08x%n", check);
            }
            return;
        }
        throw new IllegalArgumentException("Unsupported test cartridge");
    }
}
