// SPDX-License-Identifier: GPL-3.0-or-later
using BloodborneLauncher.Core;

static void Require(bool condition, string message)
{
    if (!condition) throw new InvalidOperationException(message);
}

var dir = Path.Combine(Path.GetTempPath(), "lantern-trophy-checks-" + Guid.NewGuid().ToString("N"));
Directory.CreateDirectory(dir);
try
{
    File.WriteAllText(Path.Combine(dir, TrophyTracker.LogName), "5 42\n14 100 unlocked own\n14 90 own-save guest\n16 120 unlocked guest\nbad\n0 130\n");
    var tracker = new TrophyTracker();
    tracker.SetUserDir(dir);
    Require(tracker.Unlocked.Keys.OrderBy(k => k).SequenceEqual(new[] { 0, 5, 14, 16 }), "The page reads every trophy the engine wrote");
    Require(tracker.Unlocked[14] == 90, "The earliest time of a trophy is kept");
    Require(tracker.Count == 4, "Four trophies counted");
    Require(tracker.Poll(readRunLog: false).Count == 0, "Nothing new without a change to the file");
    File.AppendAllText(tracker.LogPath, "17 140 unlocked own\n");
    Require(tracker.Poll(readRunLog: false).SequenceEqual(new[] { 17 }), "A line the engine adds while the launcher runs is found");
    var backup = tracker.Reset();
    Require(backup != null && File.Exists(backup) && tracker.Count == 0, "Reset keeps the old log as a backup and starts over");
}
finally
{
    Directory.Delete(dir, true);
}
Console.WriteLine("trophy checks: passed");
