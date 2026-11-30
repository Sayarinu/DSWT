import com.uprfvx.random.GameRandomizer;
import com.uprfvx.random.Settings;
import com.uprfvx.romio.romhandlers.Gen4RomHandler;
import com.uprfvx.romio.romhandlers.Gen5RomHandler;
import com.uprfvx.romio.romhandlers.RomHandler;

import java.io.FileInputStream;
import java.io.OutputStream;
import java.io.PrintStream;
import java.util.List;
import java.util.ResourceBundle;

public class ReplayFvxSettings {
    public static void main(String[] args) throws Exception {
        for (RomHandler.Factory factory : List.of(new Gen4RomHandler.Factory(), new Gen5RomHandler.Factory())) {
            if (!factory.isLoadable(args[0])) continue;
            RomHandler handler = factory.create();
            if (!handler.loadRom(args[0])) throw new IllegalArgumentException("Cannot load test cartridge");
            try (var file = new FileInputStream(args[2]); var log = new PrintStream(OutputStream.nullOutputStream())) {
                Settings settings = Settings.readFromFileFormat(file);
                settings.tweakForRom(handler);
                var labels = ResourceBundle.getBundle("com/uprfvx/random/gui/Bundle");
                var result = new GameRandomizer(settings, null, handler, labels, false)
                        .randomize(args[1], log, Long.parseLong(args[3]));
                if (!result.wasSaveSuccessful()) throw result.getException();
                System.out.printf("Check value %08x%n", result.getCheckValue());
                return;
            }
        }
        throw new IllegalArgumentException("Unsupported test cartridge");
    }
}
