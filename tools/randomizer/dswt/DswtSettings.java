package com.uprfvx.random.gui;

import com.uprfvx.random.*;
import com.uprfvx.random.customnames.CustomNamesSet;
import com.uprfvx.romio.DswtCartridge;
import com.uprfvx.romio.gamedata.GenRestrictions;
import com.uprfvx.romio.romhandlers.RomHandler;
import javax.swing.*;
import javax.swing.border.TitledBorder;
import java.awt.Component;
import java.awt.GridBagLayout;
import java.awt.GridBagConstraints;
import java.io.*;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;
import java.util.stream.Collectors;

/** Local stdio interface to FVX's game-specific settings model for DSWT Patcher. */
public final class DswtSettings {
    private final RomHandler cartridge;
    private final RandomizerGUI model;
    private final PrintWriter reply;
    private final Map<String, JComponent> controls = new LinkedHashMap<>();
    private CustomNamesSet names;
    private static final Path SETTINGS = Path.of("settings.rnqs");
    private static final Path PRESET = Path.of("seed.rndp");

    private DswtSettings(String rom, PrintWriter reply) throws Exception {
        this.reply = reply;
        cartridge = DswtCartridge.open(rom);
        model = new RandomizerGUI(cartridge);
        Path saved = Path.of(System.getProperty("dswt.config"), "fvx-names");
        if (Files.isRegularFile(saved)) {
            try (DataInputStream in = new DataInputStream(Files.newInputStream(saved))) { names = readNames(in); }
        } else names = CustomNamesSet.readNamesFromFile();
    }

    private void row(String type, Object... fields) {
        reply.print(type);
        for (Object field : fields) {
            reply.print('\t');
            String value = Objects.toString(field, "");
            reply.print(Base64.getEncoder().encodeToString(value.getBytes(StandardCharsets.UTF_8)));
        }
        reply.println();
    }

    private void describe(Component item, String tab, String section, String path) {
        if (!(item instanceof JComponent c) || !c.isVisible()) return;
        if (c instanceof JTabbedPane tabs) {
            for (int i = 0; i < tabs.getTabCount(); i++) {
                JScrollPane page = (JScrollPane)tabs.getComponentAt(i);
                describe(page.getViewport().getView(), tabs.getTitleAt(i), "", "");
            }
            return;
        }
        if (c instanceof JPanel panel && !(c instanceof SpinSlider)) {
            String title = "";
            if (c.getBorder() instanceof TitledBorder border) title = border.getTitle();
            if (!title.isEmpty()) section = title;
            if (!tab.equals("General")) row("panel", tab, path, title);
            for (Component child : panel.getComponents()) {
                String cell = "";
                if (panel.getLayout() instanceof GridBagLayout grid) {
                    GridBagConstraints pos = grid.getConstraints(child);
                    cell = "/" + pos.gridy + "," + pos.gridx + "," + pos.gridheight + "," + pos.gridwidth;
                }
                describe(child, tab, section, path + cell);
            }
            return;
        }
        if (c instanceof JLabel caption) {
            if (!tab.equals("General") && caption.getText() != null && !caption.getText().isBlank())
                row("caption", tab, path, caption.getText());
            return;
        }
        String key = c.getName();
        String label = "", kind, group = "";
        Object value, min = "", max = "", step = 1;
        int tickInterval = 0;
        List<String> choices = new ArrayList<>();
        if (c instanceof JCheckBox || c instanceof JRadioButton) {
            AbstractButton b = (AbstractButton)c;
            kind = c instanceof JCheckBox ? "check" : "radio";
            label = b.getText();
            value = b.isSelected() ? 1 : 0;
            ButtonGroup buttons = ((DefaultButtonModel)b.getModel()).getGroup();
            if (buttons != null) group = buttons.getElements().nextElement().getName();
        } else if (c instanceof JComboBox) {
            JComboBox<?> box = (JComboBox<?>)c;
            kind = "choice";
            value = box.getSelectedIndex();
            for (int i = 0; i < box.getItemCount(); i++) choices.add(String.valueOf(box.getItemAt(i)));
        } else if (c instanceof SpinSlider spin) {
            kind = "spin-slider";
            JSlider slider = (JSlider)spin.getComponent(0);
            value = spin.getValue(); min = slider.getMinimum(); max = slider.getMaximum();
            tickInterval = slider.getPaintLabels() ? slider.getMajorTickSpacing() : 0;

        } else if (c instanceof JSlider) {
            JSlider slider = (JSlider)c;
            kind = "slider";
            value = slider.getValue(); min = slider.getMinimum(); max = slider.getMaximum();
            tickInterval = slider.getPaintLabels() ? slider.getMajorTickSpacing() : 0;
            if (slider.getSnapToTicks()) {
                int spacing = slider.getMinorTickSpacing();
                step = Math.max(1, spacing > 0 ? spacing : slider.getMajorTickSpacing());
            }
        } else if (c instanceof JSpinner) {
            SpinnerNumberModel number = (SpinnerNumberModel)((JSpinner)c).getModel();
            kind = "number";
            value = number.getNumber(); min = number.getMinimum(); max = number.getMaximum();
            step = number.getStepSize();
        } else {
            return;
        }
        if (key == null) return;
        controls.put(key, c);
        row("control", key, tab, section, kind, label, group, value, (c instanceof SpinSlider ? c.getComponent(0).isEnabled() : c.isEnabled()) ? 1 : 0,
            min, max, String.join("\n", choices), c instanceof SpinSlider ? ((JComponent)c.getComponent(0)).getToolTipText() : c.getToolTipText(), step, path, tickInterval);
    }

    private void state() {
        controls.clear();
        describe(model.mainPanel, "General", "", "");
        row("game", cartridge.getROMName(), cartridge.generationOfPokemon(),
            model.currentRestrictions == null ? 0 : model.currentRestrictions.toInt());
    }

    private void set(String key, int value) {
        JComponent c = controls.get(key);
        if (c == null || !c.isEnabled() || (c instanceof SpinSlider && !c.getComponent(0).isEnabled())) throw new IllegalArgumentException("This setting is unavailable.");
        if (c instanceof AbstractButton) ((AbstractButton)c).setSelected(value != 0);
        else if (c instanceof JComboBox) ((JComboBox<?>)c).setSelectedIndex(value);
        else if (c instanceof JSpinner) ((JSpinner)c).setValue(value);
        else if (c instanceof SpinSlider spin) spin.setValue(value);
        else ((JSlider)c).setValue(value);
        model.enableOrDisableSubControls();
        state();
    }

    private Settings settings() {
        return model.createSettingsFromState();
    }

    private void restore(Settings settings) {
        settings.tweakForRom(cartridge);
        model.restoreStateFromSettings(settings);
        state();
    }

    private void saveSettings(Settings settings) throws IOException {
        try (FileOutputStream stream = new FileOutputStream(SETTINGS.toFile())) { settings.writeToFileFormat(stream); }
    }

    private static Settings loadSettings() throws IOException {
        try (FileInputStream stream = new FileInputStream(SETTINGS.toFile())) {
            byte[] header = stream.readNBytes(8);
            if (header.length != 8 || ByteBuffer.wrap(header).getInt(4) != stream.getChannel().size() - 8)
                throw new IOException("Incomplete settings file.");
            stream.getChannel().position(0);
            return Settings.readFromFileFormat(stream);
        }
    }

    private void command(String op, String[] a) throws Exception {
        switch (op) {
            case "state": state(); break;
            case "set": set(a[1], Integer.parseInt(a[2])); break;
            case "limit":
                GenRestrictions limits = new GenRestrictions(Integer.parseInt(a[1]));
                limits.limitToGen(cartridge.generationOfPokemon());
                if (limits.nothingSelected()) throw new IllegalArgumentException("Select at least one generation.");
                model.currentRestrictions = limits;
                model.enableOrDisableSubControls();
                state();
                break;
            case "save": saveSettings(settings()); break;
            case "load": restore(loadSettings()); break;
            case "string": row("string", settings().toString()); break;
            case "applyString":
                restore(parseSettings(a[1]));
                break;
            case "savePreset":
                try (DataOutputStream out = new DataOutputStream(Files.newOutputStream(PRESET))) {
                    out.writeInt(Version.LATEST.id); out.writeLong(Long.parseLong(a[1]));
                    out.writeUTF(settings().toString());
                    // FVX readers stop after the settings string. Preserve DSWT's custom names as an extension.
                    writeNames(out, names);
                }
                break;
            case "loadPreset":
                try (DataInputStream in = new DataInputStream(Files.newInputStream(PRESET))) {
                    int version = in.readInt();
                    long seed = in.readLong();
                    String config = in.readUTF();
                    if (version > Version.LATEST.id) throw new IOException("Preset requires a newer randomizer.");
                    if (version <= 322) config = version + config;
                    Settings preset = parseSettings(config);
                    if (!cartridge.getROMName().equals(preset.getRomName()))
                        throw new IOException("This seed preset requires " + preset.getRomName() + ".");
                    if (version <= 322 && in.available() > 0 && in.read() != 1) throw new IOException("Invalid legacy names in preset.");
                    CustomNamesSet presetNames = in.available() == 0 ? names : readNames(in);
                    restore(preset);
                    names = presetNames;
                    row("seed", seed);
                }
                break;
            case "names":
                row("names", String.join("\n", names.trainerNames()), String.join("\n", names.trainerClasses()),
                    String.join("\n", names.doublesTrainerNames()), String.join("\n", names.doublesTrainerClasses()),
                    String.join("\n", names.pokemonNicknames()));
                break;
            case "setNames":
                CustomNamesSet edited = new CustomNamesSet(lines(a[1]), lines(a[2]), lines(a[3]), lines(a[4]), lines(a[5]));
                Path destination = Path.of(System.getProperty("dswt.config"), "fvx-names");
                Path temp = Files.createTempFile(destination.getParent(), "names", ".tmp");
                try (DataOutputStream out = new DataOutputStream(Files.newOutputStream(temp))) { writeNames(out, edited); }
                try { Files.move(temp, destination, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING); }
                finally { Files.deleteIfExists(temp); }
                names = edited;
                break;
            case "prepare":
                Settings export = settings();
                if (export.isLimitPokemon() && (model.currentRestrictions == null || model.currentRestrictions.nothingSelected()))
                    throw new IllegalArgumentException("Select the generations to include.");
                if (export.isRaceMode() && export.getTrainersMod() == Settings.TrainersMod.UNCHANGED
                        && !export.isRandomizeWildPokemon())
                    throw new IllegalArgumentException("Race mode requires randomized trainers or wild encounters.");
                saveSettings(export);
                CustomNamesSet.writeNamesToFile(names);
                row("race", export.isRaceMode() ? 1 : 0);
                break;
            default: throw new IllegalArgumentException("Unknown editor command.");
        }
    }

    private static Settings parseSettings(String encoded) {
        if (Integer.parseInt(encoded.substring(0, 3)) > Version.LATEST.id)
            throw new IllegalArgumentException("Settings require a newer randomizer.");
        return Settings.fromString(encoded);
    }

    private static void writeNames(DataOutputStream out, CustomNamesSet names) throws IOException {
        for (List<String> group : List.of(names.trainerNames(), names.trainerClasses(), names.doublesTrainerNames(),
                names.doublesTrainerClasses(), names.pokemonNicknames())) {
            byte[] data = String.join("\n", group).getBytes(StandardCharsets.UTF_8);
            out.writeInt(data.length);
            out.write(data);
        }
    }

    private static CustomNamesSet readNames(DataInputStream in) throws IOException {
        List<List<String>> groups = new ArrayList<>();
        for (int i = 0; i < 5; i++) {
            int size = in.readInt();
            if (size < 0 || size > in.available()) throw new IOException("Invalid names in preset.");
            groups.add(lines(new String(in.readNBytes(size), StandardCharsets.UTF_8)));
        }
        return new CustomNamesSet(groups.get(0), groups.get(1), groups.get(2), groups.get(3), groups.get(4));
    }

    private static List<String> lines(String text) {
        return text.lines().map(String::trim).filter(line -> !line.isEmpty()).collect(Collectors.toList());
    }

    private static void export(String rom, String seed, boolean logRequested, PrintWriter reply) throws Exception {
        RomHandler handler = DswtCartridge.open(rom);
        Settings settings = loadSettings();
        settings.tweakForRom(handler);
        ResourceBundle labels = ResourceBundle.getBundle("com/uprfvx/random/gui/Bundle");
        try (PrintStream log = new PrintStream(logRequested && !settings.isRaceMode()
                ? Files.newOutputStream(Path.of("spoiler.log")) : OutputStream.nullOutputStream(), false, "UTF-8")) {
            GameRandomizer.Results result = new GameRandomizer(settings, null, handler, labels, false).randomize("output.nds", log, Long.parseLong(seed));
            if (!result.wasSaveSuccessful()) throw result.getException();
            if (logRequested && !result.wasLogSuccessful()) throw result.getLogException();
            int check = result.getCheckValue();
            reply.printf("%08x%n", check);
        }
    }

    public static void main(String[] args) {
        PrintWriter reply = new PrintWriter(System.out, true);
        System.setOut(System.err); // Engine diagnostics must never enter the protocol stream.
        try {
            if (args.length == 3) {
                export(args[0], args[1], Boolean.parseBoolean(args[2]), reply);
            } else {
                DswtSettings editor = new DswtSettings(args[0], reply);
                BufferedReader reader = new BufferedReader(new InputStreamReader(System.in, StandardCharsets.UTF_8));
                for (String line; (line = reader.readLine()) != null;) {
                    try {
                        String[] fields = line.split("\t", -1);
                        for (int i = 1; i < fields.length; i++)
                            fields[i] = new String(Base64.getDecoder().decode(fields[i]), StandardCharsets.UTF_8);
                        editor.command(fields[0], fields);
                        reply.println("ok");
                    } catch (Exception error) {
                        editor.row("error", Objects.toString(error.getMessage(), "Invalid settings."));
                    }
                }
            }
        } catch (Exception error) {
            error.printStackTrace();
            System.exit(1);
        }
        System.exit(0);
    }
}
