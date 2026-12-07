// SPDX-License-Identifier: GPL-3.0-or-later
namespace BloodborneLauncher.Core
{
    public sealed record SaveBoss(string Name, int NameId, int Defeated, int[] FightFlags, int[] DefeatOn, int[] DefeatOff, int[] LockFlags);

    public sealed record SaveLamp(int Map, int Index, int Requires, int Headstone)
    {
        public int Lit => 10007810 + Map * 10000 + Index * 20;
        public int Current => Lit + 1;
        public int Lighting => 70000200 + Map * 10000 + Index;
        public int Travel => 70000100 + Map * 10000 + Index;
        public int NameId => 70000000 + Map * 10 + Index;
        public bool Dlc => Map >= 340;
    }

    public enum BossState { Alive, Defeated }

    public enum LampWait { Boss, BloodMoon, FirstDream, FirstLoad }

    public static class SaveWorld
    {
        public static readonly SaveBoss[] Bosses =
        {
            new("Father Gascoigne", 271000, 12411800,
                new[] { 12411801, 12411802, 12411899, 12414802, 12414803, 12414804, 12414805, 12414807, 12414810, 12414811 },
                new[] { 2412, 5910, 9457 },
                Array.Empty<int>(),
                new[] { 9336, 9337, 9457, 12410151, 12410237, 12410787, 12414223, 12414800, 12414801 }),
            new("Cleric Beast", 500000, 12411700,
                new[] { 12411701, 12411702, 12411899, 12414500, 12414501, 12414502, 12414503, 12414504, 12414505, 12414600, 12414602, 12414606, 12414702, 12414703, 12414704, 12414705, 12414707, 12414708, 12414710, 12414720, 12414730, 12414731 },
                new[] { 2411, 9456 },
                Array.Empty<int>(),
                new[] { 9300, 9456, 12414223, 12414506, 12414609, 12414700, 12414701, 12415236, 72410511 }),
            new("Blood-starved Beast", 209000, 12301800,
                new[] { 12301801, 12301802, 12304500, 12304501, 12304502, 12304504, 12304505, 12304506, 12304802, 12304803, 12304805, 12304807, 12304808, 12304810, 12304811 },
                new[] { 2300, 9453, 72400512 },
                Array.Empty<int>(),
                new[] { 9339, 9453, 12300200, 12300201, 12304509, 12304800, 12304801, 72400512 }),
            new("Darkbeast Paarl", 508000, 12301700,
                new[] { 12301701, 12301702, 12304702, 12304703, 12304704, 12304705, 12304707, 12304715, 12304730, 12304731 },
                new[] { 2301, 9454 },
                Array.Empty<int>(),
                new[] { 9340, 9454, 12304700, 12304701 }),
            new("Vicar Amelia", 502000, 12401800,
                new[] { 12401801, 12401802, 12401803, 12404802, 12404803, 12404804, 12404805, 12404807, 12404808, 12404810, 12404820, 12404840, 12404841 },
                new[] { 2400, 2401, 2402, 9455, 72400512 },
                Array.Empty<int>(),
                new[] { 9301, 9455, 12400160, 12400760, 12404223, 12404800, 12404801, 72400400, 72400512 }),
            new("The Witch of Hemwick", 210000, 12201800,
                new[] { 12201801, 12201802, 12201803, 12204802, 12204803, 12204804, 12204805, 12204807, 12204808, 12204810, 12204811, 12204812, 12204814, 12204820, 12204830, 12204832, 12204835, 12204838, 12204839, 12204840, 12204841, 12204842, 12204890, 12204891 },
                new[] { 2200, 5911, 9452, 72400512 },
                Array.Empty<int>(),
                new[] { 9338, 9452, 12200130, 12201810, 12204020, 12204800, 12204801, 12204875, 12204876, 12204880, 12204881, 72400512 }),
            new("Shadow of Yharnam", 212010, 12701800,
                new[] { 12701801, 12701802, 12704802, 12704803, 12704804, 12704805, 12704840, 12704841 },
                new[] { 2700, 2701, 9463 },
                Array.Empty<int>(),
                new[] { 9463, 12704800, 12704801 }),
            new("Rom, the Vacuous Spider", 510000, 13201800,
                new[] { 13201801, 13201802, 13201803, 13204730, 13204802, 13204803, 13204804, 13204805, 13204807, 13204808, 13204809, 13204810, 13204830, 13204831 },
                new[] { 3200, 9465 },
                Array.Empty<int>(),
                new[] { 9303, 9465, 13204800, 13204811, 13204812 }),
            new("The One Reborn", 507000, 12801800,
                new[] { 12801801, 12801802, 12804802, 12804803, 12804804, 12804805, 12804806, 12804807, 12804820, 12804830, 12804831, 12804832, 12804834, 12804835, 12804836, 12804837, 12804838, 12804840, 12804880, 12804881 },
                new[] { 2800, 9464 },
                Array.Empty<int>(),
                new[] { 9305, 9464, 12800400, 12804223, 12804800, 12804801, 12804808 }),
            new("Celestial Emissary", 257000, 12421700,
                new[] { 12421702, 12424702, 12424703, 12424705, 12424710, 12424711 },
                new[] { 2420, 9458 },
                Array.Empty<int>(),
                new[] { 9458, 12424700, 12424701 }),
            new("Ebrietas, Daughter of the Cosmos", 251000, 12421800,
                new[] { 12421701, 12421801, 12421802, 12424802, 12424803, 12424804, 12424805, 12424810, 12424811 },
                new[] { 2421, 9459 },
                Array.Empty<int>(),
                new[] { 9304, 9459, 12424800, 12424801 }),
            new("Amygdala", 512000, 13301800,
                new[] { 13301801, 13301802, 13304802, 13304803, 13304804, 13304805, 13304807, 13304808, 13304820, 13304830, 13304840, 13304870, 13304871 },
                new[] { 3300, 9466 },
                Array.Empty<int>(),
                new[] { 9302, 9466, 13304800, 13304801 }),
            new("Martyr Logarius", 232000, 12501800,
                new[] { 12501801, 12501802, 12501803, 12504802, 12504803, 12504804, 12504805, 12504806, 12504807, 12504808, 12504810, 12504811 },
                new[] { 2500, 9460 },
                Array.Empty<int>(),
                new[] { 9341, 9460, 12500810, 12504223, 12504800, 12504801 }),
            new("Micolash, Host of the Nightmare", 899000, 12601850,
                new[] { 12601851, 12601852, 12601853, 12601854, 12604852, 12604853, 12604854, 12604855, 12604856, 12604860, 12604861, 12604870, 12604877, 12604878, 12604880, 12604888, 12604889, 12604930, 12604931, 12604960, 12604970, 12604980, 12604985, 12604986 },
                new[] { 1082, 2600, 9461, 12604857, 12604858 },
                Array.Empty<int>(),
                new[] { 9342, 9461, 12604731, 12604850, 12604851, 12604857, 12604858, 12604943, 12604946, 12604949, 12604952, 72600302, 72600317 }),
            new("Mergo's Wet Nurse", 551000, 12601800,
                new[] { 12601801, 12601802, 12601851, 12604802, 12604803, 12604804, 12604805, 12604815, 12604845, 12604846 },
                new[] { 2601, 9462, 12604808 },
                Array.Empty<int>(),
                new[] { 9306, 9462, 12600030, 12604732, 12604800, 12604801, 12604808 }),
            new("Ludwig the Accursed", 451000, 13401800,
                new[] { 13401801, 13401802, 13404800, 13404801, 13404803, 13404805, 13404811 },
                new[] { 3400, 3401, 3402, 3403, 9471 },
                Array.Empty<int>(),
                new[] { 9344, 9471, 13400940, 13404808, 13404809, 13404810 }),
            new("Laurence, the First Vicar", 450000, 13401850,
                new[] { 13401851, 13404850, 13404851, 13404852, 13404853, 13404854, 13404855, 13404861, 13404870 },
                new[] { 3400, 3401, 3402, 3403 },
                Array.Empty<int>(),
                new[] { 9302, 13404858, 13404859, 13404860 }),
            new("Lady Maria of the Astral Clocktower", 452000, 13501800,
                new[] { 13501801, 13501803, 13501805, 13504800, 13504801, 13504802, 13504803, 13504804, 13504805, 13504822, 13504853 },
                new[] { 3510, 3511, 3512, 3513, 6675 },
                new[] { 3515, 3516, 3517, 3518 },
                new[] { 9346, 13500950, 13500952, 13504808, 13504809, 13504810, 13504811 }),
            new("Living Failures", 403000, 13501850,
                new[] { 13501851, 13504850, 13504851, 13504852, 13504853, 13504854, 13504855, 13504895 },
                new[] { 3510, 3511, 3512, 3517 },
                new[] { 3513, 3515, 3516, 3518 },
                new[] { 9348, 13504858, 13504859, 13504860 }),
            new("Orphan of Kos", 453000, 13601800,
                new[] { 13601801, 13601802, 13604800, 13604801, 13604802, 13604803, 13604804, 13604805, 13604811, 13604820, 13604830, 13604840, 13604850 },
                new[] { 3600 },
                Array.Empty<int>(),
                new[] { 9347, 13604808, 13604809, 13604810, 13604812 }),
        };

        public static readonly SaveLamp[] Lamps =
        {
            new(211, 0, 999, 12105032),
            new(220, 0, 999, 12105031),
            new(220, 1, 12201800, 12105031),
            new(230, 0, 999, 12105030),
            new(230, 1, 12301800, 12105030),
            new(230, 2, 12301700, 12105030),
            new(240, 0, 999, 12105030),
            new(240, 1, 12401800, 12105030),
            new(241, 0, 9401, 12105030),
            new(241, 1, 999, 12105030),
            new(241, 2, 12411700, 12105030),
            new(241, 3, 12411800, 12105030),
            new(242, 0, 999, 12105030),
            new(242, 1, 12421800, 12105030),
            new(242, 2, 12421700, 12105030),
            new(250, 0, 999, 12105032),
            new(250, 1, 999, 12105032),
            new(250, 2, 12501800, 12105032),
            new(260, 0, 999, 12105033),
            new(260, 1, 12601800, 12105033),
            new(260, 2, 999, 12105033),
            new(260, 3, 999, 12105033),
            new(270, 0, 999, 12105031),
            new(270, 1, 12701800, 12105031),
            new(280, 0, 999, 12105032),
            new(280, 1, 12801800, 12105032),
            new(280, 2, 999, 12105032),
            new(280, 3, 999, 12105032),
            new(320, 0, 999, 12105031),
            new(320, 1, 999, 12105033),
            new(320, 2, 13201803, 12105031),
            new(320, 3, 999, 12105033),
            new(330, 0, 999, 12105033),
            new(330, 1, 13301800, 12105033),
            new(340, 0, 999, 12105034),
            new(340, 1, 999, 12105034),
            new(340, 2, 13401800, 12105034),
            new(340, 3, 13401850, 12105034),
            new(350, 0, 999, 12105034),
            new(350, 1, 13501850, 12105034),
            new(350, 2, 13501800, 12105034),
            new(360, 0, 999, 12105034),
            new(360, 1, 999, 12105034),
            new(360, 2, 13601800, 12105034),
        };

        public static readonly int[] Headstones = { 12105030, 12105031, 12105032, 12105033, 12105034 };

        private static readonly HashSet<int> DlcGoods = new()
        {
            2070, 2080, 2130, 2140, 4014, 4017, 4018, 4019, 4020, 4021, 4120, 4311, 4312,
        };

        public static bool IsDlcGoods(int id) => DlcGoods.Contains(id);

        public static bool IsDlcWeapon(int id) => id >= 23000000 || id / 100000 == 191;

        public static bool IsDlcArmor(int id) => id is >= 40000 and <= 43000 or >= 330000 and <= 430000;

        public static bool IsDlcBoss(SaveBoss boss) => boss.Defeated >= 13400000;

        public static bool IsLit(SaveSlot slot, SaveLamp lamp) => slot.Flag(lamp.Lit);

        public static bool CanLight(SaveSlot slot, SaveLamp lamp) => slot.Flag(lamp.Requires);

        public static void Light(SaveSlot slot, SaveLamp lamp)
        {
            if (!CanLight(slot, lamp)) throw new InvalidOperationException();
            slot.SetFlag(lamp.Lit, true);
            slot.SetFlag(lamp.Lighting, true);
            slot.SetFlag(lamp.Travel, false);
            foreach (var other in Lamps.Where(l => l.Map == lamp.Map && l != lamp)) slot.SetFlag(other.Current, false);
            slot.SetFlag(lamp.Current, true);
        }

        public static void PutOut(SaveSlot slot, SaveLamp lamp)
        {
            var wasCurrent = slot.Flag(lamp.Current);
            slot.SetFlag(lamp.Lit, false);
            slot.SetFlag(lamp.Current, false);
            slot.SetFlag(lamp.Lighting, false);
            slot.SetFlag(lamp.Travel, false);
            var map = Lamps.Where(l => l.Map == lamp.Map).ToList();
            foreach (var other in map.Where(l => !slot.Flag(l.Lit))) slot.SetFlag(other.Current, false);
            if (!wasCurrent || map.Any(l => slot.Flag(l.Current))) return;
            var next = map.FirstOrDefault(l => slot.Flag(l.Lit));
            if (next != null) slot.SetFlag(next.Current, true);
        }

        public static int LightAll(SaveSlot slot, bool main, bool dlc)
        {
            var lit = 0;
            foreach (var lamp in Lamps.Where(l => l.Dlc ? dlc : main))
            {
                slot.SetFlag(lamp.Travel, false);
                if (IsLit(slot, lamp) || !CanLight(slot, lamp)) continue;
                Light(slot, lamp);
                lit++;
            }
            return lit;
        }

        public static SaveBoss? RequiredBoss(SaveLamp lamp) => Bosses.FirstOrDefault(b => b.Defeated == lamp.Requires);

        public static LampWait Waits(SaveLamp lamp) => lamp.Requires switch
        {
            999 => LampWait.FirstLoad,
            9401 => LampWait.FirstDream,
            13201803 => LampWait.BloodMoon,
            _ => LampWait.Boss,
        };

        public static BossState State(SaveSlot slot, SaveBoss boss) => slot.Flag(boss.Defeated) ? BossState.Defeated : BossState.Alive;

        public static void MarkDefeated(SaveSlot slot, SaveBoss boss)
        {
            slot.SetFlag(boss.Defeated, true);
            foreach (var flag in boss.DefeatOn) slot.SetFlag(flag, true);
            foreach (var flag in boss.DefeatOff) slot.SetFlag(flag, false);
        }

        public static void FightAgain(SaveSlot slot, SaveBoss boss)
        {
            slot.SetFlag(boss.Defeated, false);
            foreach (var flag in boss.FightFlags) slot.SetFlag(flag, false);
        }

        public static void LockAgain(SaveSlot slot, SaveBoss boss)
        {
            FightAgain(slot, boss);
            foreach (var flag in boss.LockFlags) slot.SetFlag(flag, false);
        }
    }
}
