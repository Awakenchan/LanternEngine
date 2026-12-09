// SPDX-License-Identifier: GPL-3.0-or-later
using BloodborneLauncher.Core;

return args.Length > 0 && args[0] == "edit" ? Edit(args[1..]) : Check(args);

static void Require(bool condition, string message)
{
    if (!condition) throw new InvalidOperationException(message);
}

static void Name(byte[] bytes, int at)
{
    var text = "Fixture";
    for (var i = 0; i < text.Length; i++) bytes[at + i * 2] = (byte)text[i];
}

static byte[] Fixture()
{
    var bytes = new byte[SaveSlot.FileSize];
    void W(int at, uint value) => BitConverter.TryWriteBytes(bytes.AsSpan(at, 4), value);
    const int table = 0x54;
    var at = table;
    W(at, 0xC0800000); W(at + 4, 0x8000C544); at += 0x28;
    W(at, 0x80800001); W(at + 4, 8000000); W(at + 8, 250); W(at + 16, 1);
    for (var slot = 0; slot < 5; slot++) W(at + 20 + slot * 8, 0x80000000);
    at += 0x3C;
    for (var slot = 2; slot < SaveSlot.TableSlots; slot++) { W(at + 4, 0xFFFFFFFF); at += 8; }
    var player = at;
    W(player + 0x80, 155);
    W(player + 0x84, 12345);
    W(player + 0x74, 40);
    foreach (var (offset, value) in new[] { (0x30, 40u), (0x38, 42u), (0x48, 40u), (0x50, 20u), (0x58, 40u), (0x60, 23u) }) W(player + offset, value);
    Name(bytes, player + 0x98);
    W(player + 0x25C, 2);
    var inventory = player + 0x260;
    W(inventory, 0x80800001); W(inventory + 4, 8000000); W(inventory + 8, 1); W(inventory + 12, 0x7C830040);
    W(inventory + 16, 0xB00003E8); W(inventory + 20, 0x400003E8); W(inventory + 24, 7); W(inventory + 28, 0x02710041);
    var keys = inventory + SaveSlot.InventoryCapacity * 16;
    W(keys, 0);
    var face = keys + 4 + SaveSlot.KeyCapacity * 16 + 64;
    bytes[face] = (byte)'F'; bytes[face + 1] = (byte)'A'; bytes[face + 2] = (byte)'C'; bytes[face + 3] = (byte)'E';
    var storage = face + 0xF0;
    W(storage, 1);
    W(storage + 4, 0xB00003E8); W(storage + 8, 0x400003E8); W(storage + 12, 300); W(storage + 16, 0x02710040);
    var size = (uint)(storage + 4 + SaveSlot.StorageCapacity * 16 + 0x94 - table);
    var header = new uint[]
    {
        0x41, 0x18010000, 5000, table, size + 241, table, size, table + size + 158, 0,
        table + size, 150, table + size + 150, 8, table + size + 241, 150001,
    };
    for (var i = 0; i < header.Length; i++) W(i * 4, header[i]);
    var pool = header[13];
    W(15 * 4, pool + 150001);
    W(16 * 4, 100);
    W(17 * 4, pool + 150001 + 100);
    W(18 * 4, 180);
    W(19 * 4, pool + 150001 + 180);
    W(20 * 4, 0x20004);
    bytes[pool + 150001 + 180 + 0x20003] = 1;
    bytes[pool + 150001 + 180 + 0x20004 + 0x1026] = 0xAB;
    bytes[pool + 150001 + 180 + 0x20004 + 0x1027] = 0xCD;
    return bytes;
}

static int Check(string[] saves)
{
    var fixture = Fixture();
    var slot = SaveSlot.Parse(fixture);
    Require(slot.ToBytes().AsSpan().SequenceEqual(fixture), "Round trip without edits must give the same bytes");
    Require(slot.Name == "Fixture" && slot.Level == 155 && slot.Echoes == 12345 && slot.Insight == 40, "Fields of the fixture");
    Require(slot.Items.Count == 3, "Fixture items");

    Require(SaveStore.Title("Hunter", "test", true) == "Hunter (test)", "A hunter title names its profile when profiles are shown");
    Require(SaveStore.Title("Hunter", "Main", false) == "Hunter", "A hunter title is the name alone with one profile");
    Require(SaveStore.Title("", "test", true) == "? (test)" && SaveStore.Title("", "Main", false) == "?", "A nameless hunter shows a question mark");
    Require(SaveStore.Title("Hunter", "", true) == "Hunter", "A hunter title skips an empty profile");
    Require(SaveStore.Title("Hunter", "test", true) != SaveStore.Title("Hunter", "Main", true), "Same names in two profiles read differently");

    SaveCharacter H(string profile, int slot, string name, int level) => new(profile, slot, name, level, "", DateTime.MinValue, 0, 0);
    var titles = SaveStore.Titles(new[] { H("test", 0, "Hunter", 22), H("Main", 0, "Hunter", 10), H("Main", 1, "Hunter", 155) }, true);
    Require(titles.SequenceEqual(new[] { "Hunter (test)", "Hunter (Main, level 10)", "Hunter (Main, level 155)" }), "Only clashing titles get the level: " + string.Join(" | ", titles));
    titles = SaveStore.Titles(new[] { H("Main", 0, "Hunter", 10), H("Main", 1, "Hunter", 155) }, false);
    Require(titles.SequenceEqual(new[] { "Hunter (level 10)", "Hunter (level 155)" }), "Clashing titles with one profile get the level: " + string.Join(" | ", titles));
    titles = SaveStore.Titles(new[] { H("Main", 0, "Hunter", 10), H("Main", 1, "Eileen", 10) }, false);
    Require(titles.SequenceEqual(new[] { "Hunter", "Eileen" }), "Unique titles stay as they are: " + string.Join(" | ", titles));
    titles = SaveStore.Titles(new[] { H("Main", 0, "Hunter", 10), H("Main", 3, "Hunter", 10), H("Main", 1, "Hunter", 155) }, false);
    Require(titles.SequenceEqual(new[] { "Hunter (level 10, slot 1)", "Hunter (level 10, slot 4)", "Hunter (level 155)" }), "Same name and level fall back to the slot: " + string.Join(" | ", titles));
    titles = SaveStore.Titles(new[] { H("Main", 0, "hunter", 10), H("Main", 1, "Hunter", 155) }, false);
    Require(titles.SequenceEqual(new[] { "hunter (level 10)", "Hunter (level 155)" }), "Titles differing only in case clash: " + string.Join(" | ", titles));
    Require(SaveStore.Titles(Array.Empty<SaveCharacter>(), true).Count == 0, "No hunters give no titles");

    Require(SaveSlot.FlagBlock(9456) == 45 && SaveSlot.FlagBlock(12401800) == 169 && SaveSlot.FlagBlock(2410) == 10, "Flag blocks");
    Require(SaveSlot.FlagBlock(72410100) == 119 + 5 && SaveSlot.FlagBlock(11100000) == null, "Flag areas");
    var flagged = SaveSlot.Parse(fixture);
    flagged.SetFlag(12401800, true);
    Require(flagged.Flag(12401800) && !flagged.Flag(12401801), "A flag sets one bit");
    flagged.SetFlag(12401800, false);
    Require(flagged.ToBytes().AsSpan().SequenceEqual(fixture), "Clearing a flag restores the bytes");

    var edited = SaveSlot.Parse(fixture);
    edited.SetStat(SaveStat.Vitality, 50);
    Require(edited.Stat(SaveStat.Vitality) == 50 && edited.Level == 165, "A stat moves the level with it");
    edited.SetStat(SaveStat.Vitality, 40);
    Require(edited.ToBytes().AsSpan().SequenceEqual(fixture), "Undoing a stat restores the bytes");
    Throws(() => edited.SetStat(SaveStat.Vitality, 100), "Stats stop at 99");
    Throws(() => edited.SetEchoes(-1), "Echoes can't be negative");
    Throws(() => edited.SetInsight(100), "Insight stops at 99");

    var goods = SaveSlot.Parse(fixture);
    goods.AddGoods(1000, 3, 10000, false);
    Require(goods.Items.Single(i => i.List == SaveList.Inventory && i.Id == 1000).Quantity == 10, "Giving a held item adds to its stack");
    goods.AddGoods(4114, 1, 680060, true);
    var key = goods.Items.Single(i => i.List == SaveList.KeyItems);
    Require(key.Handle == 0xB0001012 && key.ItemId == 0x40001012 && key.Packed == (680060u << 12), "A key item's record");
    goods.AddGoods(1200, 2, 40010, false);
    var added = goods.Items.Single(i => i.Id == 1200);
    Require(added.Position == 2 && added.Packed == ((40010u << 12) | 0x42), "A new item takes the next free place");
    Require(SaveSlot.Parse(goods.ToBytes()).Items.Count == 5, "Given items survive a new parse");

    var gear = SaveSlot.Parse(fixture);
    var moved = gear.FlagPool;
    gear.SetFlag(12401800, true);
    gear.AddWeapon(7000300, 200, 510000 - 300, new[] { 1u, 1u, 0x80000000, 0x80000000, 0x80000000 });
    gear.AddArmor(230000, 0, 100000);
    Require(gear.FlagPool == moved + 2 * 0x34, "The flag pool moves with the item table");
    Require(gear.Flag(12401800), "Flags survive the move");
    var again = SaveSlot.Parse(gear.ToBytes());
    Require(again.Items.Count(i => i.List == SaveList.Inventory) == 4, "Given gear is in the inventory");
    var weapon = again.Items.Single(i => i.Id == 7000300);
    var armor = again.Items.Single(i => i.Category == 1);
    Require(weapon.Handle == 0x80800002 && armor.Handle == 0x90800003, "Gear handles take the next free table index, past the gem's");
    Require(again.Gear.Count == SaveSlot.TableSlots, "The table keeps its size");
    Require(again.Name == "Fixture" && again.Level == 155, "Player data moved whole");
    var many = SaveSlot.Parse(fixture);
    var firstGoods = many.Items.First(i => i.Category == 4);
    for (var i = 0; i < 12; i++) many.AddWeapon(7000300, 200, 510000 - 300, new[] { 1u, 1u, 0x80000000, 0x80000000, 0x80000000 });
    many.AddArmor(230000, 0, 100000);
    many.AddWeapon(7000300, 200, 510000 - 300, new[] { 1u, 1u, 0x80000000, 0x80000000, 0x80000000 });
    many.SetQuantity(firstGoods, firstGoods.Quantity + 1);
    var manyAgain = SaveSlot.Parse(many.ToBytes());
    var givenWeapons = manyAgain.Items.Where(i => i.Id == 7000300 && i.Category == 0).ToList();
    Require(givenWeapons.Count == 13, "Many of one weapon can be given in one go");
    Require(manyAgain.Items.Where(i => i.List == SaveList.Inventory).Select(i => i.Handle).Distinct().Count() == manyAgain.Items.Count(i => i.List == SaveList.Inventory), "Given gear never shares a handle");
    Require(manyAgain.Items.Where(i => i.Category <= 1).All(i => manyAgain.Gear.Any(g => g.Handle == i.Handle && g.ItemId == i.ItemId)), "Every given item has its own table entry");
    Require(manyAgain.Items.First(i => i.Position == firstGoods.Position && i.List == firstGoods.List).Quantity == firstGoods.Quantity + 1, "A quantity edit still finds its item after gear moved the lists");
    var grown = gear.ToBytes();
    Require(grown[again.LogicalEnd - 1] == 0xAB, "The last byte of the save moves with it");
    Require(grown[again.LogicalEnd + 2 * 0x34 - 2 * 0x34 + 1] == fixture[again.LogicalEnd + 1], "What lies past the save stays where it is");

    Throws(() => SaveSlot.Parse(new byte[100]), "A short file is refused");
    var broken = (byte[])fixture.Clone();
    broken[0] = 0x42;
    Throws(() => SaveSlot.Parse(broken), "An unknown version is refused");
    broken = (byte[])fixture.Clone();
    broken[0x18] ^= 1;
    Throws(() => SaveSlot.Parse(broken), "A broken section table is refused");
    broken = (byte[])fixture.Clone();
    BitConverter.TryWriteBytes(broken.AsSpan(0x54 + 0x28 + 0x3C, 4), 0x12345678u);
    Throws(() => SaveSlot.Parse(broken), "An unknown item entry is refused");

    var summary = new byte[SaveSlotSummary.FileSize];
    Name(summary, 0x1096 + 0x192);
    var levelled = SaveSlotSummary.WithLevel(summary, 1, "Fixture", 200);
    Require(levelled != null && SaveSlotSummary.Level(levelled, 1) == 200, "The summary takes the new level");
    Require(SaveSlotSummary.WithLevel(summary, 1, "Other", 200) == null, "A summary of another name is left alone");

    StoreChecks(fixture);

    foreach (var boss in SaveWorld.Bosses)
        foreach (var flag in boss.FightFlags.Concat(boss.DefeatOn).Concat(boss.DefeatOff).Concat(boss.LockFlags).Append(boss.Defeated))
            Require(SaveSlot.FlagBlock(flag) != null, $"{boss.Name}: flag {flag} has no place in the pool");
    foreach (var lamp in SaveWorld.Lamps)
        foreach (var flag in new[] { lamp.Lit, lamp.Current, lamp.Lighting, lamp.Travel, lamp.Requires, lamp.Headstone })
            Require(SaveSlot.FlagBlock(flag) != null, $"Lamp {lamp.NameId}: flag {flag} has no place in the pool");
    LampChecks(fixture);

    Require(SaveWorld.Bosses.Count(SaveWorld.IsDlcBoss) == 5, "The Old Hunters has five bosses here");
    Require(SaveWorld.Lamps.Length == 44 && SaveWorld.Lamps.Count(l => l.Dlc) == 10, "44 lamps, ten of them in The Old Hunters");
    Require(SaveWorld.IsDlcWeapon(31000000) && SaveWorld.IsDlcWeapon(19100000) && !SaveWorld.IsDlcWeapon(19000000) && !SaveWorld.IsDlcWeapon(8101000), "Weapons of The Old Hunters");
    Require(SaveWorld.IsDlcArmor(371000) && SaveWorld.IsDlcArmor(41000) && !SaveWorld.IsDlcArmor(71000) && !SaveWorld.IsDlcArmor(920000), "Armor of The Old Hunters");

    var real = 0;
    foreach (var path in saves)
        foreach (var file in Directory.Exists(path) ? Directory.GetFiles(path, "userdata*", SearchOption.AllDirectories) : new[] { path })
        {
            var bytes = File.ReadAllBytes(file);
            if (bytes.Length != SaveSlot.FileSize || SaveSlot.IsEmptySlot(bytes)) continue;
            var parsed = SaveSlot.Parse(bytes);
            Require(parsed.ToBytes().AsSpan().SequenceEqual(bytes), $"{file}: round trip");
            real++;
            var sum = parsed.Stat(SaveStat.Vitality) + parsed.Stat(SaveStat.Endurance) + parsed.Stat(SaveStat.Strength) + parsed.Stat(SaveStat.Skill) + parsed.Stat(SaveStat.Bloodtinge) + parsed.Stat(SaveStat.Arcane);
            Require(sum - 50 == parsed.Level, $"{file}: level is the stats' sum less 50 ({sum} vs {parsed.Level})");
            Require(parsed.LogicalEnd <= SaveSlot.FileSize, $"{file}: logical end");
        }
    if (saves.Length > 0) Console.WriteLine($"{real} real save(s) round-tripped");
    Console.WriteLine("Save editor checks passed");
    return 0;
}

static void StoreChecks(byte[] fixture)
{
    var root = Path.Combine(Path.GetTempPath(), "lantern-save-editor-" + Guid.NewGuid().ToString("N"));
    try
    {
        var folder = Path.Combine(root, "savedata", "1", "CUSA00207", "SPRJ0005");
        Directory.CreateDirectory(folder);
        var file = Path.Combine(folder, "userdata0001");
        var summaryPath = Path.Combine(folder, "userdata0010");
        File.WriteAllBytes(file, fixture);
        var summary = new byte[SaveSlotSummary.FileSize];
        Name(summary, 0x1096 + 0x192);
        File.WriteAllBytes(summaryPath, summary);
        var place = new SavePlace("Test", Path.Combine(root, "savedata"), folder, Path.Combine(root, "backups"));
        var character = SaveStore.Characters(place).Single();
        Require(character.Slot == 1 && character.Name == "Fixture", "The character is listed");
        Require(character.BossesDefeated == 0, "A fresh character has no bosses defeated");
        var older = character with { Profile = "Main", Saved = new DateTime(2026, 1, 1) };
        var newer = character with { Profile = "Main", Saved = new DateTime(2026, 6, 1) };
        var other = character with { Profile = "Other", Saved = new DateTime(2026, 9, 1) };
        Require(SaveStore.DefaultCharacter(new[] { older, newer, other }, "Main") == 1, "The current profile's latest save opens first");
        Require(SaveStore.DefaultCharacter(new[] { older, other }, "Missing") == 1, "With no match the latest save opens first");
        Require(SaveStore.DefaultCharacter(Array.Empty<SaveCharacter>(), "Main") == -1, "No characters, nothing opens");

        var edit = SaveSlot.Parse(fixture);
        edit.SetStat(SaveStat.Arcane, 30);
        edit.AddGoods(1200, 2, 40010, false);
        if (SaveStore.GameProcessRunning())
        {
            Throws(() => SaveStore.Commit(place, character, fixture, edit), "A running game refuses the write");
            Require(File.ReadAllBytes(file).AsSpan().SequenceEqual(fixture), "A refused write changes nothing");
            Console.WriteLine("Store write checks skipped: the game is running");
            return;
        }
        var made = SaveStore.Commit(place, character, fixture, edit);
        Require(Directory.Exists(made), "A write leaves a backup");
        Require(File.ReadAllBytes(Path.Combine(made, "savedata", "1", "CUSA00207", "SPRJ0005", "userdata0001")).AsSpan().SequenceEqual(fixture), "The backup holds the old bytes");
        var now = File.ReadAllBytes(file);
        Require(now.AsSpan().SequenceEqual(edit.ToBytes()), "The save holds the edit");
        Require(SaveSlotSummary.Level(File.ReadAllBytes(summaryPath), 1) == edit.Level, "The title menu's level follows");
        Throws(() => SaveStore.Commit(place, character, fixture, edit), "A save changed since it was opened is refused");
        Require(File.ReadAllBytes(file).AsSpan().SequenceEqual(now), "A refused write changes nothing");

        var first = SaveStore.Backups(place).Single();
        SaveStore.Revert(place, first);
        Require(File.ReadAllBytes(file).AsSpan().SequenceEqual(fixture), "Revert puts the old bytes back");
        Require(SaveSlotSummary.Level(File.ReadAllBytes(summaryPath), 1) == 0, "Revert puts the summary back");
        Require(SaveStore.Backups(place).Count == 2, "Revert backs up what it replaces");

        var empty = Path.Combine(place.Backups, "2020-01-01_00-00-00");
        Directory.CreateDirectory(Path.Combine(empty, "savedata"));
        Require(SaveStore.Backups(place).All(b => b.Dir != empty), "An empty backup is not listed");
        Throws(() => SaveStore.Revert(place, new SaveEditBackup(empty, DateTime.Now)), "An empty backup is refused");
        Require(File.ReadAllBytes(file).AsSpan().SequenceEqual(fixture), "A refused revert changes nothing");
    }
    finally
    {
        Directory.Delete(root, recursive: true);
    }
}

static void LampChecks(byte[] fixture)
{
    var groups = new (int Headstone, int[] Flags)[]
    {
        (12105030, new[] { 12307810, 12307830, 12307850, 12307851, 12407810, 12407830, 12407831, 12417810, 12417830, 12417850, 12417870, 12417871, 12427810, 12427830, 12427850, 12427851, 72300200, 72300201, 72300202, 72400200, 72400201, 72410200, 72410201, 72410202, 72410203, 72420200, 72420201, 72420202 }),
        (12105031, new[] { 12207810, 12207830, 12207831, 12707810, 12707830, 12707831, 13207810, 13207850, 13207851, 72200200, 72200201, 72700200, 72700201, 73200200, 73200202 }),
        (12105032, new[] { 12117810, 12117811, 12507810, 12507830, 12507850, 12507851, 12807810, 12807830, 12807850, 12807870, 12807871, 72110200, 72500200, 72500201, 72500202, 72800200, 72800201, 72800202, 72800203 }),
        (12105033, new[] { 12607810, 12607830, 12607850, 12607870, 12607871, 13207830, 13207870, 13207871, 13307810, 13307830, 13307831, 72600200, 72600201, 72600202, 72600203, 73200201, 73200203, 73300200, 73300201 }),
        (12105034, new[] { 13407810, 13407830, 13407850, 13407870, 13407871, 13507810, 13507830, 13507850, 13507851, 13607810, 13607830, 13607850, 13607851, 73400200, 73400201, 73400202, 73400203, 73500200, 73500201, 73500202, 73600200, 73600201, 73600202 }),
    };
    Require(groups.Select(g => g.Headstone).SequenceEqual(SaveWorld.Headstones), "Five headstones");
    Require(SaveWorld.Lamps.Select(l => l.Lit).Distinct().Count() == 44 && SaveWorld.Lamps.All(l => SaveWorld.Headstones.Contains(l.Headstone)), "Each lamp has its own flags and a headstone");
    Require(SaveWorld.Lamps.Count(l => SaveWorld.Waits(l) == LampWait.Boss) == 18 && SaveWorld.Lamps.Where(l => SaveWorld.Waits(l) == LampWait.Boss).All(l => SaveWorld.RequiredBoss(l) != null), "Lamps that wait for a boss name it");
    Require(SaveWorld.Lamps.Count(l => SaveWorld.Waits(l) == LampWait.BloodMoon) == 1 && SaveWorld.Lamps.Count(l => SaveWorld.Waits(l) == LampWait.FirstDream) == 1, "The Rom lamp waits for the blood moon and Central Yharnam's first lamp for the Dream");

    foreach (var (headstone, flags) in groups)
    {
        var lamps = SaveWorld.Lamps.Where(l => l.Headstone == headstone).ToList();
        var before = SaveSlot.Parse(fixture);
        before.SetFlag(999, true);
        foreach (var lamp in lamps) before.SetFlag(lamp.Requires, true);
        var after = SaveSlot.Parse(before.ToBytes());
        foreach (var lamp in lamps) SaveWorld.Light(after, lamp);
        var expected = SaveSlot.Parse(before.ToBytes());
        foreach (var flag in flags) expected.SetFlag(flag, true);
        Require(after.ToBytes().AsSpan().SequenceEqual(expected.ToBytes()), $"Headstone {headstone}: lighting its lamps sets exactly the lit, current and lighting flags");
        Require(lamps.All(l => SaveWorld.IsLit(after, l)) && !after.Flag(headstone), $"Headstone {headstone}: lamps lit, the headstone itself is left to the game");
        foreach (var lamp in lamps) SaveWorld.PutOut(after, lamp);
        Require(after.ToBytes().AsSpan().SequenceEqual(before.ToBytes()), $"Headstone {headstone}: putting the lamps out gives the old bytes back");
    }

    var start = SaveSlot.Parse(fixture);
    start.SetFlag(999, true);
    var boss = SaveWorld.Lamps.Single(l => l.Map == 230 && l.Index == 1);
    Require(!SaveWorld.CanLight(start, boss), "A lamp behind a living boss can't be lit");
    Throws(() => SaveWorld.Light(start, boss), "Lighting a lamp behind a living boss is refused");
    var all = SaveSlot.Parse(start.ToBytes());
    Require(SaveWorld.LightAll(all, true, false) == 19 && SaveWorld.LightAll(SaveSlot.Parse(start.ToBytes()), true, true) == 24, "Light all skips the lamps that wait for a boss or the first Dream visit");
    Require(SaveWorld.Lamps.All(l => SaveWorld.IsLit(all, l) == (!l.Dlc && l.Requires == 999)), "Light all lights the base game's open lamps only");
    Require(SaveWorld.Bosses.All(b => all.Flag(b.Defeated) == start.Flag(b.Defeated)) && SaveWorld.Headstones.All(h => !all.Flag(h)), "Light all touches no boss or headstone");

    var old = SaveSlot.Parse(start.ToBytes());
    foreach (var lamp in SaveWorld.Lamps) old.SetFlag(lamp.Travel, true);
    SaveWorld.LightAll(old, true, true);
    Require(SaveWorld.Lamps.All(l => !old.Flag(l.Travel)), "Light all clears the travel requests an older editor left on, lit or not");

    var moved = SaveSlot.Parse(start.ToBytes());
    var first = SaveWorld.Lamps.Single(l => l.Map == 250 && l.Index == 0);
    var second = SaveWorld.Lamps.Single(l => l.Map == 250 && l.Index == 1);
    moved.SetFlag(second.Lit, true);
    moved.SetFlag(second.Current, true);
    SaveWorld.Light(moved, first);
    Require(moved.Flag(first.Current) && !moved.Flag(second.Current), "Lighting a lamp makes it the map's current one, as the game does");
    SaveWorld.PutOut(moved, first);
    Require(moved.Flag(second.Current) && !moved.Flag(first.Current), "Putting out the current lamp hands current to another lit lamp of the map");
    var third = SaveWorld.Lamps.Single(l => l.Map == 250 && l.Index == 2);
    moved.SetFlag(third.Current, true);
    SaveWorld.PutOut(moved, second);
    Require(SaveWorld.Lamps.Where(l => l.Map == 250).All(l => !moved.Flag(l.Current)), "A stale current flag on an unlit lamp is cleared");
    Require(SaveWorld.LightAll(SaveSlot.Parse(moved.ToBytes()), true, false) == SaveWorld.LightAll(SaveSlot.Parse(start.ToBytes()), true, false), "Light all counts only lamps it lights");

    var bits = SaveSlot.Parse(start.ToBytes());
    var oldLamp = SaveWorld.Lamps.Single(l => l.Map == 230 && l.Index == 0);
    Require(SaveSlot.FlagBlock(oldLamp.Lit) == 858, "12307810 sits in pool block 858 (zone 7)");
    var at = bits.FlagPool + 858 * 125 + 101;
    Require((bits.ToBytes()[at] & 0x20) == 0, "12307810 starts off");
    SaveWorld.Light(bits, oldLamp);
    var lit = bits.ToBytes();
    Require(lit[at] == 0x30, "Lighting Old Yharnam's first lamp sets mask 0x20 (12307810, lit) and 0x10 (12307811, current) of pool byte block 858 + 101");

    RealSaveCheck(fixture);
}

static void Plant(byte[] bytes, int block, string hex)
{
    var slot = SaveSlot.Parse(bytes);
    var at = slot.FlagPool + SaveSlot.FlagBlock(block * 1000)!.Value * 125;
    Convert.FromHexString(hex).CopyTo(bytes, at);
}

static void RealSaveCheck(byte[] fixture)
{
    const string before12307 = "0000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000300000000000000000000000000000000000000000000000";
    const string before72300 = "0000000000000000000000000e0000000000000000000000008000000000000000000000000c002000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000";
    const string before12301 = "0000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000800000000000000000000000080000000000000000000000000000000000000000000000000";
    const string game12307 = "0000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000200003000000000000000000000000000000000000000000";
    const string game72300 = "0000000000000000000000000e000000000000000000000000c000000000000000000000000c002000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000";
    var before = (byte[])fixture.Clone();
    Plant(before, 12307, before12307);
    Plant(before, 72300, before72300);
    Plant(before, 12301, before12301);
    var game = (byte[])before.Clone();
    Plant(game, 12307, game12307);
    Plant(game, 72300, game72300);
    var gameSlot = SaveSlot.Parse(game);
    gameSlot.SetFlag(72300101, false);
    var edited = SaveSlot.Parse(before);
    var lamp = SaveWorld.Lamps.Single(l => l.Map == 230 && l.Index == 1);
    Require(SaveWorld.CanLight(edited, lamp) && !SaveWorld.IsLit(edited, lamp), "Real save: Old Yharnam's second lamp is open and unlit before");
    SaveWorld.Light(edited, lamp);
    Require(edited.ToBytes().AsSpan().SequenceEqual(gameSlot.ToBytes()), "Real save: lighting Old Yharnam's second lamp gives the flags the game set when the owner lit it, and clears the old editor's travel request");
}

static void Throws(Action action, string message)
{
    try
    {
        action();
    }
    catch (Exception)
    {
        return;
    }
    throw new InvalidOperationException(message);
}

static int Edit(string[] args)
{
    var input = args[0];
    var output = args[1];
    var gameDir = args[2];
    var slot = SaveSlot.Parse(File.ReadAllBytes(input));
    var catalog = SaveCatalog.TryLoad(gameDir, "en", out var problem) ?? throw new InvalidOperationException(problem);
    foreach (var command in args[3..])
    {
        var parts = command.Split(':');
        switch (parts[0])
        {
            case "echoes": slot.SetEchoes(int.Parse(parts[1])); break;
            case "insight": slot.SetInsight(int.Parse(parts[1])); break;
            case "stat": slot.SetStat(Enum.Parse<SaveStat>(parts[1]), int.Parse(parts[2])); break;
            case "goods":
                var goods = catalog.GoodsById[int.Parse(parts[1])];
                slot.AddGoods(goods.Id, int.Parse(parts[2]), goods.Sort, goods.KeyItem);
                break;
            case "allgoods":
                foreach (var g in catalog.Goods) slot.AddGoods(g.Id, 1, g.Sort, g.KeyItem);
                break;
            case "weapon":
                var weapon = catalog.Weapons.Single(w => w.Id == int.Parse(parts[1]));
                slot.AddWeapon(weapon.Id, weapon.Durability, weapon.Sort, weapon.GemSlots);
                break;
            case "armor":
                var armor = catalog.Armor.Single(a => a.Id == int.Parse(parts[1]));
                slot.AddArmor(armor.Id, armor.Durability, armor.Sort);
                break;
            case "qty":
                var list = Enum.Parse<SaveList>(parts[1]);
                slot.SetQuantity(slot.Items.Single(i => i.List == list && i.Id == int.Parse(parts[2])), int.Parse(parts[3]));
                break;
            case "defeat": SaveWorld.MarkDefeated(slot, SaveWorld.Bosses.Single(b => b.Defeated == int.Parse(parts[1]))); break;
            case "fight": SaveWorld.FightAgain(slot, SaveWorld.Bosses.Single(b => b.Defeated == int.Parse(parts[1]))); break;
            case "lock": SaveWorld.LockAgain(slot, SaveWorld.Bosses.Single(b => b.Defeated == int.Parse(parts[1]))); break;
            case "lamp":
                var lamp = SaveWorld.Lamps.Single(l => l.NameId == int.Parse(parts[1]));
                if (parts[2] == "1") SaveWorld.Light(slot, lamp); else SaveWorld.PutOut(slot, lamp);
                break;
            case "lamps": SaveWorld.LightAll(slot, true, parts[1] == "1"); break;
            case "list":
                Console.OutputEncoding = System.Text.Encoding.UTF8;
                Console.WriteLine($"goods {catalog.Goods.Count} ({catalog.Goods.Count(g => g.Dlc)} DLC) weapons {catalog.Weapons.Count} ({catalog.Weapons.Count(w => w.Dlc)} DLC) armor {catalog.Armor.Count} ({catalog.Armor.Count(a => a.Dlc)} DLC) lamps {catalog.Lamps.Count} ({catalog.Lamps.Count(l => l.Dlc)} DLC)");
                Console.WriteLine(string.Join(", ", catalog.Goods.Where(g => g.Dlc).Select(g => g.Name)));
                Console.WriteLine(string.Join(", ", catalog.Armor.Where(a => a.Dlc).Select(a => a.Name)));
                foreach (var l in catalog.Lamps) Console.WriteLine($"lamp {l.Lamp.NameId} {l.Lamp.Lit} {l.Area}: {l.Name}");
                foreach (var i in slot.Items.Take(int.Parse(parts[1]))) Console.WriteLine($"{i.List} {catalog.ItemName(i.ItemId)} x{i.Quantity}");
                break;
            default: throw new ArgumentException(command);
        }
    }
    File.WriteAllBytes(output, slot.ToBytes());
    Console.WriteLine($"{slot.Name} level {slot.Level}, {slot.Echoes} echoes, {slot.Insight} insight, room for {slot.GearRoom} more gear");
    return 0;
}
