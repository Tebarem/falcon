using System.Globalization;
using Falcon;

namespace Dronefall;

/// <summary>
/// Frame time, fps, and CPU, RAM and GPU use, at the top left of the game view while playing
/// (refreshed four times a second; F3 shows and hides it). "game" is this process, the editor
/// included while playing in it; "system" is everything running. The game's RAM is Task
/// Manager's figure (its memory in physical RAM); "committed" is all it has allocated. Call
/// Update from OnUpdate.
/// </summary>
public static class PerformanceHud
{
    private const float Interval = 0.25f;
    private static bool s_hidden = true;  // (the game has its own screen: F3 for the figures)
    private static float s_timer = Interval;

    public static void Update(float dt)
    {
        if (Input.Pressed(Key.F3))
        {
            s_hidden = !s_hidden;
            s_timer = Interval;
            if (s_hidden)
                Hud.Clear();
        }
        if (s_hidden || (s_timer += dt) < Interval)
            return;
        s_timer = 0f;
        PerformanceStats p = Performance.Current;
        Hud.Show(
            $"FPS   {Number(p.Fps, "0"),6}    {Number(p.FrameMsAvg, "0.00")} ms   (slowest {Number(p.FrameMsMax, "0.00")} ms)\n" +
            $"CPU   {Percent(p.CpuProcess)} game    {Percent(p.CpuSystem)} system\n" +
            $"GPU   {Percent(p.GpuProcess)} game    {Percent(p.GpuSystem)} system\n" +
            $"RAM   {Size(p.RamProcessMB),9} game ({Size(p.RamProcessCommittedMB)} committed)    {Size(p.RamUsedMB)} / {Size(p.RamTotalMB)} system\n" +
            $"VRAM  {Size(p.VramProcessMB),9} game    {Size(p.VramTotalMB)} on the GPU");
    }

    private static string Number(float v, string format) => v.ToString(format, CultureInfo.InvariantCulture);

    private static string Percent(float v) => v < 0f ? "   n/a" : (Number(v, "0") + "%").PadLeft(6);

    private static string Size(float mb) =>
        mb < 0f ? "n/a" : mb >= 1024f ? Number(mb / 1024f, "0.00") + " GB" : Number(mb, "0") + " MB";
}
