using System;
using System.Text;
using System.Text.Json;
using Falcon;

namespace Dronefall;

/// <summary>
/// The game's screens: it tells the page (UI/Game) what to show, and takes what the player does
/// there. The page draws the HUD, the level-up cards and the title, pause and end screens; this
/// sends it the run's state when it changes and the HUD's numbers ten times a second, and starts,
/// pauses and restarts the run. Every choice has a key as well as a button: in the editor's Play
/// the mouse belongs to the game's view, so the page is only looked at there.
/// </summary>
public sealed class Screens : GameSystem
{
    private string _shown = "";
    private float _hudWait;
    private readonly StringBuilder _json = new();

    public override int Order => 50;

    public override void OnStart() => _shown = "";

    public override void OnStop() => Audio.SetBusVolume(Bus.Music, 1f);

    public override void OnUpdate(float dt)
    {
        Player? player = DronefallGame.Player;
        if (player == null)
            return;

        while (Ui.TryReceive(out string json))
            FromPage(json);

        bool enter = Input.Pressed(Key.Return) || Input.Pressed(Key.KpEnter);
        if (enter && Run.State != RunState.Playing)
            Simulation.Begin();
        if (Input.Pressed(Key.P) && Run.State == RunState.Playing && !Progress.Choosing)
            Run.Paused = !Run.Paused;

        string state = Run.State switch
        {
            RunState.Title => "title",
            RunState.Down => "down",
            RunState.Won => "won",
            _ => Progress.Choosing ? "choose" : Run.Paused ? "paused" : "play",
        };
        // (A screen with buttons frees the mouse; so does the pilot: nobody is at it.)
        Input.MouseLocked = state == "play" && !Demo.On;
        if (state != _shown)
        {
            // The screens' own sounds, and the music held back behind a screen.
            if (state == "play" && _shown is "title" or "down" or "won")
                Audio.Play2D("Assets/Audio/Start.fsound");
            else if (state == "paused")
                Audio.Play2D("Assets/Audio/Pause.fsound");
            else if (state == "play" && _shown == "paused")
                Audio.Play2D("Assets/Audio/Resume.fsound");
            Audio.SetBusVolume(Bus.Music, state is "play" or "choose" ? 1f : 0.45f);
            _shown = state;
            SendState(state);
            _hudWait = 1f;
        }
        if ((_hudWait += dt) >= 0.1f && Run.State == RunState.Playing)
        {
            _hudWait = 0f;
            SendHud(player);
        }
    }

    private void FromPage(string json)
    {
        using JsonDocument message = JsonDocument.Parse(json);
        if (!message.RootElement.TryGetProperty("type", out JsonElement type))
            return;
        switch (type.GetString())
        {
            case "ready":  // (the page loaded, or loaded again: everything from the start)
                _shown = "";
                break;
            case "start":
            case "restart":
                if (Run.State != RunState.Playing)
                    Simulation.Begin();
                break;
            case "resume":
                Run.Paused = false;
                break;
            case "pick":
                if (message.RootElement.TryGetProperty("index", out JsonElement index) && index.TryGetInt32(out int i) && i >= 0 && i < 3)
                    Player.PickedOnScreen = (byte)(i + 1);  // (the next tick's input takes it)
                break;
        }
    }

    private void SendState(string state)
    {
        _json.Clear();
        _json.Append("{\"type\":\"state\",\"state\":\"").Append(state).Append("\",\"time\":").Append((int)Run.Seconds)
            .Append(",\"level\":").Append(Progress.Level).Append(",\"kills\":").Append(Run.Kills).Append(",\"choices\":[");
        for (int k = 0; k < Progress.ChoiceCount; ++k)
        {
            Upgrade u = Progress.Choices[k];
            _json.Append(k > 0 ? "," : "").Append("{\"id\":").Append((int)u).Append(",\"level\":").Append(Progress.Of(u) + 1)
                .Append(",\"text\":\"").Append(Progress.Describe(u)).Append("\"}");
        }
        _json.Append("]}");
        Ui.Send(_json.ToString());
    }

    private void SendHud(Player player)
    {
        int dash = player.DashCooldown == 0 ? 100 : 100 - player.DashCooldown * 100 / Player.DashCooldownTicks;
        // The Carrier's health, in hundredths (-1: it is not here).
        int carrier = Director.CarrierOut ? Horde.Find(EnemyKind.Carrier) : -1;
        int boss = carrier < 0 ? -1 : (int)MathF.Ceiling(Horde.Health[carrier] * 100f / Horde.Types[(int)EnemyKind.Carrier].Health);
        _json.Clear();
        _json.Append("{\"type\":\"hud\",\"hp\":").Append(player.Health).Append(",\"max\":").Append(player.MaxHealth)
            .Append(",\"xp\":").Append(Progress.Xp).Append(",\"need\":").Append(Progress.XpNeeded)
            .Append(",\"level\":").Append(Progress.Level).Append(",\"time\":").Append((int)Run.Seconds)
            .Append(",\"kills\":").Append(Run.Kills).Append(",\"dash\":").Append(dash).Append(",\"boss\":").Append(boss).Append(",\"slots\":[");
        bool first = true;
        for (int u = 0; u < Progress.Kinds; ++u)
        {
            if (Progress.Levels[u] == 0)
                continue;
            _json.Append(first ? "" : ",").Append('[').Append(u).Append(',').Append(Progress.Levels[u]).Append(']');
            first = false;
        }
        _json.Append("]}");
        Ui.Send(_json.ToString());
    }
}
