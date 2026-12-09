// SPDX-License-Identifier: GPL-3.0-or-later
using BloodborneLauncher.Core;

static class StampChecks
{
    public static void Run(Action<bool, string> require)
    {
        const string package = """{ "version": "0.9.43", "engine": "x" }""";
        var unstamped = typeof(Updater).Assembly.GetCustomAttributes(typeof(System.Reflection.AssemblyMetadataAttribute), false)
            .OfType<System.Reflection.AssemblyMetadataAttribute>()
            .FirstOrDefault(a => a.Key == "LanternUnstampedVersion")?.Value ?? "";
        require(unstamped == "0.9.9", $"The launcher assembly names its csproj default version (got '{unstamped}')");

        var reads = 0;
        string? Read() { reads++; return package; }

        var linux = Updater.ResolveStamp(new Version(0, 9, 9, 0), "0.9.9+3f2a1b", unstamped, Read);
        require(linux == (new Version(0, 9, 43), 0), $"An unstamped 0.9.9 launcher takes package.json's version (got {linux})");

        var bare = Updater.ResolveStamp(new Version(0, 9, 9, 0), "", unstamped, Read);
        require(bare == (new Version(0, 9, 43), 0), "An unstamped launcher without informational version takes package.json's version");

        var dotnet = Updater.ResolveStamp(new Version(1, 0, 0, 0), "1.0.0+abc", unstamped, Read);
        require(dotnet == (new Version(0, 9, 43), 0), "A 1.0.0 launcher still takes package.json's version");

        var betaPackage = Updater.ResolveStamp(new Version(0, 9, 9, 0), "0.9.9", unstamped, () => """{ "version": "0.9.44-beta.2" }""");
        require(betaPackage == (new Version(0, 9, 44), 200), "An unstamped launcher takes package.json's beta number");

        reads = 0;
        var stamped = Updater.ResolveStamp(new Version(0, 9, 43, 0), "0.9.43+abc", unstamped, Read);
        require(stamped == (new Version(0, 9, 43), 0) && reads == 0, "A stamped launcher keeps its own version and never reads package.json");

        var stampedBeta = Updater.ResolveStamp(new Version(0, 9, 44, 0), "0.9.44-beta.3", unstamped, () => """{ "version": "0.9.43" }""");
        require(stampedBeta == (new Version(0, 9, 44), 300), "A stamped beta keeps its own version over an older package.json");

        var missing = Updater.ResolveStamp(new Version(0, 9, 9, 0), "0.9.9", unstamped, () => null);
        require(missing == (new Version(0, 9, 9), 0), "Without package.json an unstamped launcher keeps 0.9.9");

        var broken = Updater.ResolveStamp(new Version(0, 9, 9, 0), "0.9.9", unstamped, () => "{ not json");
        require(broken == (new Version(0, 9, 9), 0), "A broken package.json is ignored");

        var number = Updater.ResolveStamp(new Version(0, 9, 9, 0), "0.9.9", unstamped, () => """{ "version": 5 }""");
        require(number == (new Version(0, 9, 9), 0), "A package.json whose version is a number is ignored, not thrown");

        var nested = Updater.ResolveStamp(new Version(0, 9, 9, 0), "0.9.9", unstamped, () => """{ "version": { "x": 1 } }""");
        require(nested == (new Version(0, 9, 9), 0), "A package.json whose version is an object is ignored, not thrown");

        var noMetadata = Updater.ResolveStamp(new Version(0, 9, 9, 0), "0.9.9", "", Read);
        require(noMetadata == (new Version(0, 9, 9), 0), "Without the csproj default only 1.0.0 counts as unstamped");

        var linuxRelease = Updater.ResolveStamp(new Version(0, 9, 9, 0), "0.9.9", unstamped, Read);
        require(new Updater.Release(new Version(0, 9, 43), 0, "v0.9.43", "", "", "", null, null, null, 0, 0).IsNewerThan(linuxRelease.Version, linuxRelease.Beta) == false,
            "0.9.43 is not offered as newer to the unstamped launcher of a 0.9.43 package");
        require(Updater.TryVersion("v0.9.44-beta.1", out var betaVersion, out var betaNumber) && betaVersion == new Version(0, 9, 44) && betaNumber == 100,
            "The tag v0.9.44-beta.1 reads as 0.9.44 beta 1");
        var beta1 = new Updater.Release(betaVersion, betaNumber, "v0.9.44-beta.1", "", "", "", null, null, null, 0, 0);
        require(beta1.IsNewerThan(new Version(0, 9, 43), 0), "0.9.44 beta 1 is offered as newer to a 0.9.43 launcher on the beta channel");
        require(!new Updater.Release(new Version(0, 9, 43), 0, "v0.9.43", "", "", "", null, null, null, 0, 0).IsNewerThan(betaVersion, betaNumber),
            "0.9.43 is not offered as newer to 0.9.44 beta 1");
        require(Updater.Label(betaVersion, betaNumber) == "v0.9.44 beta 1", "0.9.44 beta 1 shows as v0.9.44 beta 1");
        var betaFromPackage = Updater.ResolveStamp(new Version(0, 9, 9, 0), "0.9.9", unstamped, () => """{ "version": "0.9.44-beta.1", "engine": "lantern-room17-0944b1", "platform": "linux-x64" }""");
        require(betaFromPackage == (new Version(0, 9, 44), 100), "An unstamped Linux launcher in a 0.9.44 beta 1 package shows 0.9.44 beta 1");
        require(Updater.EngineId != "lantern-room17-0943", "The engine id differs from 0.9.43's, so the update replaces the whole package");
    }
}
