import com.uprfvx.romio.romhandlers.Gen4RomHandler;
import com.uprfvx.romio.romhandlers.Gen5RomHandler;
import com.uprfvx.romio.romhandlers.RomHandler;

import java.util.stream.Collectors;

/** Read the species IDs actually written by a DSWT launcher export. */
class ReadStarters {
    public static void main(String[] args) {
        for (RomHandler.Factory factory : new RomHandler.Factory[]{new Gen4RomHandler.Factory(), new Gen5RomHandler.Factory()}) {
            if (!factory.isLoadable(args[0])) continue;
            RomHandler game = factory.create();
            if (!game.loadRom(args[0])) throw new IllegalArgumentException("Cannot open randomized cartridge");
            System.out.println(game.getStarters().stream().map(p -> Integer.toString(p.getNumber()))
                    .collect(Collectors.joining(",")));
            return;
        }
        throw new IllegalArgumentException("Unsupported test cartridge");
    }
}
