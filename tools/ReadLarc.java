// Read the V4.10 LARC layouts and call the original display routines on
// an isolated copy of the prepared host RAM. This does not render audio.
import ghidra.app.plugin.processors.sleigh.SleighLanguage;
import ghidra.app.script.GhidraScript;
import java.io.DataOutputStream;
import java.io.PrintWriter;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.BitSet;
import java.util.TreeMap;

public class ReadLarc extends GhidraScript {
    private static final int BANK_A_WORDS = 0xbba2, STACK = 0xb800, LCD = 0x8100, RETURN = 0xdead0;
    private byte[] memory;
    private ByteBuffer ram;
    private CachedPcodeCpu cpu;
    private int sp;
    private boolean sizeCycle;
    private boolean allSizes;
    private boolean checkFixedDisplays;
    private int displayIndex = -1;
    private final TreeMap<Integer, BitSet> displayDependencies = new TreeMap<>();

    private int word(int address) { return Short.toUnsignedInt(ram.getShort(address)); }
    private String label(int address, int limit) {
        int end = address;
        while (end < address + limit && memory[end] != 0) ++end;
        return new String(memory, address, end - address, StandardCharsets.US_ASCII).replace('\t', ' ').strip();
    }

    private void call(int address, int until, int... args) {
        ram.putInt(STACK, RETURN);
        for (int i = 0; i < args.length; ++i) ram.putInt(STACK + 4 + 4*i, args[i]);
        cpu.setRegister(sp, 4, STACK);
        cpu.jump(address);
        for (int step = 0; cpu.pc() != until && step < 10000; ++step) cpu.step();
        if (cpu.pc() != until) throw new IllegalStateException("Display call did not return at " + Integer.toHexString(cpu.pc()));
    }

    private String display(int routine, int index, int raw) {
        ram.putShort(BANK_A_WORDS + index * 2, (short)raw);
        Arrays.fill(memory, LCD, LCD + 48, (byte)' ');
        displayIndex = index;
        try {
            call(routine, RETURN, 0, index, LCD);
        } finally {
            displayIndex = -1;
        }
        return label(LCD + 12, 32).replaceAll(" +", " ");
    }

    private void noteDisplayRead(int address, int width) {
        if (!checkFixedDisplays || displayIndex < 0) return;
        for (int addr = Math.max(address, BANK_A_WORDS); addr < Math.min(address + width, BANK_A_WORDS + 2 * 64); ++addr) {
            int index = (addr - BANK_A_WORDS) / 2;
            if (index != displayIndex)
                displayDependencies.computeIfAbsent(displayIndex, ignored -> new BitSet()).set(index);
        }
    }

    private int pitchStep(int index) {
        // Stop at the original call to the DSP driver. Its arguments are the
        // already calculated magnitude and sign, before the SRAM writes.
        call(0x06ce84, 0x06cfc0, 0, index);
        int stack = cpu.register(sp, 4);
        int magnitude = ram.getInt(stack + 12), sign = ram.getInt(stack + 16);
        if (sign < 0 || sign > 1 || magnitude < 0 || magnitude > (sign == 0 ? 227 : 128))
            throw new IllegalStateException("Pitch step outside the ROM display range");
        return (sign << 8) | magnitude;
    }

    private void pitchDisplays(Path output) throws Exception {
        try (var rows = new PrintWriter(Files.newBufferedWriter(output.resolve("pitch-labels.tsv")))) {
            for (int sign = 0; sign < 2; ++sign) {
                for (int magnitude = 0; magnitude <= (sign == 0 ? 227 : 128); ++magnitude) {
                    memory[0xbae0] = (byte)sign;
                    memory[0xbae4] = (byte)magnitude;
                    rows.printf("%d\t%s%n", (sign << 8) | magnitude, display(0x06d3f8, 6, 12));
                }
            }
        }
        try (var rows = new PrintWriter(Files.newBufferedWriter(output.resolve("pitch-interval.tsv")))) {
            for (int interval = 0; interval < 24; ++interval) {
                ram.putShort(BANK_A_WORDS + 2 * 6, (short)interval);
                ram.putShort(BANK_A_WORDS + 2 * 9, (short)interval);
                for (int fine = 0; fine < 65; ++fine) {
                    ram.putShort(BANK_A_WORDS + 2 * 8, (short)fine);
                    ram.putShort(BANK_A_WORDS + 2 * 11, (short)fine);
                    int step = pitchStep(6);
                    if (step != pitchStep(9)) throw new IllegalStateException("Pitch interval differs across channels");
                    rows.printf("%d\t%d\t%d%n", interval, fine, step);
                }
            }
        }
        try (var rows = new PrintWriter(Files.newBufferedWriter(output.resolve("pitch-glide.tsv")))) {
            for (int value = 0; value < 484; ++value) {
                ram.putShort(BANK_A_WORDS + 2 * 7, (short)value);
                ram.putShort(BANK_A_WORDS + 2 * 10, (short)value);
                int step = pitchStep(7);
                if (step != pitchStep(10)) throw new IllegalStateException("Pitch glide differs across channels");
                rows.printf("%d\t%d%n", value, step);
            }
        }
        cpu.startPreparation();
        // Pitch handlers, LARC action dispatch and the driver branches
        // exercised by live controls outside the factory load paths.
        for (int[] range : new int[][]{{0x06cc00, 0x06d800}, {0x07ab00, 0x07ac00},
                                       {0x07ba00, 0x07c300}, {0x098800, 0x098b00},
                                       {0x075500, 0x075600}})
            cpu.prepareRange(range[0], range[1], 2);
        try (var out = new DataOutputStream(Files.newOutputStream(output.resolve("host-controls.pcode")))) {
            cpu.writeCode(out);
        }
    }

    private void dopplerDisplays(Path output, int descriptor) throws Exception {
        int table = ram.getInt(descriptor + 10);
        int speed = word(ram.getInt(table + 2) + 8);
        int time = word(ram.getInt(table + 2 + 4) + 8);
        int distance = word(ram.getInt(table + 2 + 8) + 8);
        // The original distance formatter multiplies the capped time by
        // the Distance Q word plus two. Cover every achievable capped time.
        var measured = new BitSet();
        try (var times = new PrintWriter(Files.newBufferedWriter(output.resolve("doppler-time.tsv")));
             var distances = new PrintWriter(Files.newBufferedWriter(output.resolve("doppler-distance.tsv")))) {
            times.println("speed\tword\tdisplay");
            distances.println("speed\ttime\tword\tdisplay");
            for (int s = 0; s < speed; ++s) {
                ram.putShort(BANK_A_WORDS, (short)s);
                for (int t = 0; t < time; ++t) {
                    String text = display(0x06c100, 1, t);
                    times.printf("%d\t%d\t%s%n", s, t, text);
                    int tenths = Integer.parseInt(text.split(" ")[0].replace(".", ""));
                    if (measured.get(tenths)) continue;
                    measured.set(tenths);
                    for (int d = 0; d < distance; ++d)
                        distances.printf("%d\t%d\t%d\t%s%n", s, t, d, display(0x06c200, 2, d));
                }
            }
        }
        cpu.startPreparation();
        // Parameter and PLAY handlers, LARC dispatch, and the original HSP driver.
        for (int[] range : new int[][]{{0x06c000, 0x06c700}, {0x07ab00, 0x07ac00},
                                       {0x07ba00, 0x07c800}, {0x080b00, 0x080d00},
                                       {0x089600, 0x089a00}, {0x098400, 0x098700},
                                       {0x098800, 0x099200}})
            cpu.prepareRange(range[0], range[1], 2);
        try (var out = new DataOutputStream(Files.newOutputStream(output.resolve("host-controls.pcode")))) {
            cpu.writeCode(out);
        }
    }

    private void masteringLevelDisplays(Path output, int algorithm, int descriptor) throws Exception {
        int coarse = (algorithm == 0x32 || algorithm == 0x70) ? 12 : 0;
        int fine = coarse + 1;
        int table = ram.getInt(descriptor + 10);
        int coarsePositions = word(ram.getInt(table + 2 + 4 * coarse) + 8);
        int finePositions = word(ram.getInt(table + 2 + 4 * fine) + 8);
        int originalCoarse = word(BANK_A_WORDS + 2 * coarse);
        int originalFine = word(BANK_A_WORDS + 2 * fine);
        try (var rows = new PrintWriter(Files.newBufferedWriter(output.resolve("mastering-level.tsv")))) {
            rows.println("coarse\tfine\tlevel_display\tfine_display");
            for (int level = 0; level < coarsePositions; ++level) {
                for (int trim = 0; trim < finePositions; ++trim) {
                    ram.putShort(BANK_A_WORDS + 2 * fine, (short)trim);
                    String levelText = display(0x070188, coarse, level);
                    rows.printf("%d\t%d\t%s\t%s%n", level, trim, levelText, display(0x070188, fine, trim));
                }
            }
        } finally {
            ram.putShort(BANK_A_WORDS + 2 * coarse, (short)originalCoarse);
            ram.putShort(BANK_A_WORDS + 2 * fine, (short)originalFine);
        }
        cpu.startPreparation();
        // The shared filter/mixer edits, LARC dispatch and the original driver.
        for (int[] range : new int[][]{{0x06dc00, 0x071500}, {0x074e00, 0x075600}, {0x076800, 0x076e00},
                                       {0x079c00, 0x079f00}, {0x07ab00, 0x07ac00}, {0x07ba00, 0x07d000},
                                       {0x087f00, 0x089000}, {0x089600, 0x089a00}, {0x091a00, 0x092100},
                                       {0x098400, 0x099100}})
            cpu.prepareRange(range[0], range[1], 2);
        if (algorithm == 0x32 || algorithm == 0x70) {
            cpu.prepareRange(0x078b94, 0x079c00, 2);
            cpu.prepareRange(0x099108, 0x0991d0, 2);
        }
        try (var out = new DataOutputStream(Files.newOutputStream(output.resolve("host-controls.pcode")))) {
            cpu.writeCode(out);
        }
    }

    private void hallDependencies(Path output, int table, int[] sizes) throws Exception {
        try (var out = new PrintWriter(Files.newBufferedWriter(output.resolve("hall-dependent.tsv")))) {
            out.println("size\tdco_group\tindex\tword\tdisplay");
            for (int size : sizes) {
                ram.putShort(BANK_A_WORDS, (short)size);
                // Stop after the ROM stores the size scale, before any HSP side effects.
                call(0x7771e, 0x777c2, 0, 0);
                for (int dco : new int[]{0, 10}) {
                    ram.putShort(BANK_A_WORDS + 23*2, (short)dco);
                    for (int index : new int[]{2, 5}) {
                        int count = word(ram.getInt(table + 2 + 4*index) + 8);
                        int formatter = index == 2 ? 0x78070 : 0x783f2;
                        for (int raw = 0; raw < count; ++raw)
                            out.printf("%d\t%d\t%d\t%d\t%s%n", size, dco, index, raw, display(formatter, index, raw));
                    }
                }
            }
        }
    }

    private void extendedReverbDisplays(Path output, boolean random) throws Exception {
        int sizes = random ? 39 : 45;
        try (var out = new PrintWriter(Files.newBufferedWriter(output.resolve("size-dependent.tsv")))) {
            out.println("size\tmode\tindex\tword\tdisplay");
            for (int size = 0; size < sizes; ++size) {
                ram.putShort(BANK_A_WORDS, (short)size);
                for (int mode : random ? new int[]{0, 10} : new int[]{0}) {
                    if (random) ram.putShort(BANK_A_WORDS + 2*19, (short)mode);
                    // This is the original store to the size scale, before
                    // the setup starts preparing any HSP messages.
                    call(0x7306c, 0x73110, 0, 0);
                    for (int raw = 0; raw < (random ? 65 : 64); ++raw)
                        out.printf("%d\t%d\t2\t%d\t%s%n", size, mode, raw, display(0x733aa, 2, raw));
                    if (random) for (int raw = 0; raw < 256; ++raw)
                        out.printf("%d\t%d\t5\t%d\t%s%n", size, mode, raw, display(0x783f2, 5, raw));
                }
            }
        }
    }

    // The AU host saved only its live parameter RAM. Execute the LCD routines
    // on those bytes without calling the Size setter or changing the DCO group.
    private void liveHallDisplays(Path output) throws Exception {
        try (var out = new PrintWriter(Files.newBufferedWriter(output.resolve("live-displays.tsv")))) {
            out.println("grant\tgroup\tstep\tsize\tdco\tsize_scale\tindex\tcurrent\tword\tdisplay");
            for (int grant : new int[]{79,92}) for (String group : new String[]{"cycle","cycle-effects"}) {
                byte[] contexts = Files.readAllBytes(output.resolve(grant+"T/"+group+"-7.pcm.contexts"));
                if (contexts.length % 0x1400 != 0) throw new IllegalStateException("Partial live RAM snapshot");
                for (int start = 0; start < contexts.length; start += 0x1400) {
                    System.arraycopy(contexts,start,memory,0xb000,0x1400);
                    int size = word(BANK_A_WORDS), dco = word(BANK_A_WORDS+46), scale = word(0xbb58);
                    for (int index : new int[]{2,5}) {
                        int current = word(BANK_A_WORDS+2*index);
                        int formatter = index == 2 ? 0x78070 : 0x783f2;
                        for (int raw=0; raw < (index == 2 ? 64 : 256); ++raw)
                            out.printf("%d\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%s%n",
                                grant,group,start/0x1400,size,dco,scale,index,current,raw,display(formatter,index,raw));
                    }
                }
            }
        }
    }

    private void dump(Path state, Path output, int algorithm, int descriptor, boolean sizeBoundaries) throws Exception {
        byte[] image = Files.readAllBytes(state.resolve("host.state"));
        int start = image.length - 0x100000;
        if (start < 4 || ByteBuffer.wrap(image).getInt(start - 4) != 0x100000) throw new IllegalArgumentException("Invalid host memory");
        memory = Arrays.copyOfRange(image, start, image.length);
        ram = ByteBuffer.wrap(memory);
        if (word(0xbe70) != algorithm || word(0xc1fe) != 1) throw new IllegalArgumentException("Incorrect program or sample rate");
        var language = (SleighLanguage)currentProgram.getLanguage();
        sp = (int)language.getRegister("SP").getOffset();
        var space = language.getProgramCounter().getAddress().getAddressSpace();
        int bytes = language.getRegisters().stream().filter(r -> r.getAddress().getAddressSpace().equals(space))
            .mapToInt(r -> r.getOffset() + r.getMinimumByteSize()).max().orElseThrow();
        cpu = new CachedPcodeCpu(language, null, memory, new byte[bytes], RETURN, new CachedPcodeCpu.Bus() {
            public void read(int a, int n) { noteDisplayRead(a, n); }
            public void write(int a, int n, int v) { }
            public boolean userop(String name) { throw new IllegalStateException(name); }
        });
        int layout = ram.getInt(descriptor + 22), table = ram.getInt(descriptor + 10);
        if (sizeCycle) {
            liveHallDisplays(output);
            return;
        }
        if (sizeBoundaries) {
            hallDependencies(output, table, allSizes ? java.util.stream.IntStream.range(0,32).toArray() : new int[]{0,30,31});
            return;
        }
        int cursor = layout + 6;
        try (var rows = new PrintWriter(Files.newBufferedWriter(output.resolve("layout-" + algorithm + ".tsv")));
             var scales = new PrintWriter(Files.newBufferedWriter(output.resolve("scales-" + algorithm + ".tsv")))) {
            var measured = new BitSet();
            rows.println("page\tfader\tpage_label\tname\tindex\tkind\tpositions\tfactory_word\tfactory_display\tformatter\tsetup\tedit\tdata");
            scales.println("index\tword\tdisplay");
            for (int page = 1; page <= Byte.toUnsignedInt(memory[layout + 4]); ++page) {
                String header = label(ram.getInt(cursor), 24);
                cursor += 4;
                for (int fader = 1; fader <= 6; ++fader, cursor += 14) {
                    if (ram.getInt(cursor) == 0 || memory[cursor + 4] == 4) continue;
                    int index = word(cursor + 6), p = ram.getInt(table + 2 + 4 * index);
                    int positions = word(p + 8), original = word(BANK_A_WORDS + 2 * index);
                    int format = ram.getInt(cursor + 10);
                    rows.printf("%d\t%d\t%s\t%s\t%d\t%d\t%d\t%d\t%s\t%06x\t%06x\t%06x\t%06x%n",
                        page, fader, header, label(ram.getInt(cursor), 24), index, Byte.toUnsignedInt(memory[cursor + 4]),
                        positions, original, display(format, index, original), format, ram.getInt(p), ram.getInt(p + 4), ram.getInt(p + 10));
                    if (!measured.get(index)) {
                        for (int raw = 0; raw < positions; ++raw)
                            scales.printf("%d\t%d\t%s%n", index, raw, display(format, index, raw));
                        measured.set(index);
                    }
                    ram.putShort(BANK_A_WORDS + index * 2, (short)original);
                }
            }
        }
        if (algorithm == 2) {
            hallDependencies(output, table, java.util.stream.IntStream.range(0, 32).toArray());
            // Read all twenty DCO positions at the Size available in the AU.
            ram.putShort(BANK_A_WORDS, (short)30);
            call(0x7771e, 0x777c2, 0, 0);
            try (var out = new PrintWriter(Files.newBufferedWriter(output.resolve("hall-decay-modes.tsv")))) {
                out.println("dco\tindex\tword\tdisplay");
                for (int dco = 0; dco < 20; ++dco) {
                    ram.putShort(BANK_A_WORDS + 2 * 23, (short)dco);
                    for (int index : new int[]{2, 5}) {
                        int count = word(ram.getInt(table + 2 + 4 * index) + 8);
                        int formatter = index == 2 ? 0x78070 : 0x783f2;
                        for (int raw = 0; raw < count; ++raw)
                            out.printf("%d\t%d\t%d\t%s%n", dco, index, raw, display(formatter, index, raw));
                    }
                }
            }
        } else if (algorithm == 3) {
            try (var out = new PrintWriter(Files.newBufferedWriter(output.resolve("delay-master.tsv")))) {
                out.println("master_word\tindex\tword\tdisplay");
                for (int master = 0; master <= 150; ++master) {
                    ram.putShort(BANK_A_WORDS + 2 * 20, (short)master);
                    for (int index = 6; index <= 9; ++index) {
                        for (int raw : new int[]{0, 1, 313, 385, 3606, 7212, 8182, 16363}) {
                            out.printf("%d\t%d\t%d\t%s%n",
                                master, index, raw, display(0x960b4, index, raw));
                        }
                    }
                }
            }
        }
    }

    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length == 5 && args[2].equals("--algorithm")) {
            Path output = Path.of(args[1]);
            Files.createDirectories(output);
            int algorithm = Integer.decode(args[3]);
            int descriptor = Integer.decode(args[4]);
            checkFixedDisplays = true;
            dump(Path.of(args[0]), output, algorithm, descriptor, false);
            if (algorithm == 0x12) pitchDisplays(output);
            if (algorithm == 0x0b) dopplerDisplays(output, descriptor);
            if (algorithm == 0x0f || algorithm == 0x32 || algorithm == 0x70 || algorithm == 0x82)
                masteringLevelDisplays(output, algorithm, descriptor);
            // A static label table is valid only when the formatter does not
            // consult any other fader in the live program record.
            try (var rows = new PrintWriter(Files.newBufferedWriter(output.resolve("display-dependencies.txt")))) {
                displayDependencies.forEach((index, reads) -> rows.println(index + " " + reads));
            }
            println("Algorithm LARC displays complete");
            return;
        }
        if (args.length >= 3 && (args[2].equals("--random-hall") || args[2].equals("--ambience"))) {
            boolean random = args[2].equals("--random-hall");
            dump(Path.of(args[0]), Path.of(args[1]), random ? 0x67 : 0x68,
                 random ? 0xa5204 : 0xa6964, false);
            extendedReverbDisplays(Path.of(args[1]), random);
            cpu.startPreparation();
            // The reverb handlers share this host ROM region. Other firmware
            // pages are exported from the individual factory exercises.
            cpu.prepareRange(0x71a00, 0x74000, 2);
            for (int page : new int[]{0x74c, 0x755, 0x756, 0x757, 0x758, 0x759, 0x79d,
                                      0x878, 0x879, 0x950, 0x951, 0x953, 0x985})
                cpu.prepareRange(page << 8, (page + 1) << 8, 2);
            try (var stream = new DataOutputStream(Files.newOutputStream(Path.of(args[1]).resolve("host-controls.pcode")))) {
                cpu.writeCode(stream);
            }
            if (!random && args.length == 4) {
                // Warehouse recalls a factory Spin word above the fader's
                // range. Read its LCD from the actual prepared program.
                Path warehouse = Path.of(args[1]).resolve("warehouse-layout");
                Files.createDirectories(warehouse);
                dump(Path.of(args[3]), warehouse, 0x68, 0xa6964, false);
            }
            println("Reverb LARC displays complete");
            return;
        }
        if (args.length == 3 && args[2].equals("--reverb-06")) {
            Path state = Path.of(args[0]), output = Path.of(args[1]);
            dump(state, output, 6, 0x9cd92, false);
            allSizes = true;
            dump(state, output, 6, 0x9cd92, true);
            println("Reverb 06 LARC displays complete");
            return;
        }
        if (args.length == 3 && args[2].equals("--all-hall-sizes")) {
            allSizes = true;
            dump(Path.of(args[0]),Path.of(args[1]),2,0x9b794,true);
            println("All Hall Size display positions complete");
            return;
        }
        if (args.length == 3 && args[2].equals("--size-cycle")) {
            sizeCycle = true;
            dump(Path.of(args[0]),Path.of(args[1]),2,0x9b794,false);
            println("Live Hall Size cycle displays complete");
            return;
        }
        Path output = Path.of(args[2]);
        Files.createDirectories(output);
        boolean boundaries = args[1].equals("--size-boundaries");
        dump(Path.of(args[0]), output, 2, 0x9b794, boundaries);
        if (boundaries) {
            println("Hall Size boundary display map complete");
            return;
        }
        dump(Path.of(args[1]), output, 3, 0xb21ae, false);
        println("Both 48 kHz LARC maps complete");
    }
}
