using Cue;

// 二つの Timeline の長さから通常速度を求め、二周目だけ同じ時間内に経路を二周分進める
[Script("sample.FlightDirector", "Timeline flight", 1)]
public sealed class FlightDirector : Behaviour
{
    [Property("path", "Flight path")]
    private ObjectRef path;
    [Property("craft", "Player craft")]
    private ObjectRef craft;

    private string score = "336a1000-a0b1-4c25-86d9-000000000100";
    private string route = "336a1000-a0b1-4c25-86d9-000000000200";
    private int phase;
    private double previous;
    private double hold;
    private bool paused;
    private bool resumed;
    private double frozen;

    protected override void Start()
    {
        SetMainCamera();
    }

    protected override void Update()
    {
        if (phase == 0)
        {
            PlayTimeline(score, true, 1.0);
            PlayTimeline(route, true, 1.0);
            phase = 1;
            Report(0, "Flight|begin");
        }
        else if (phase == 1 || phase == 2)
        {
            Fly();
        }
        else
        {
            CheckControls();
        }

        var distance = GetTimelineInfo(route).Position;
        var point = SampleSpline(Resolve(path), distance);
        SetPosition(Resolve(craft), point.Position);
        var status = phase == 1 ? "CRUISE   /   1x" : (phase == 2 ? "INTERCEPT   /   2x" : "REWIND");
        if (paused)
        {
            status = "PAUSE";
        }
        Label(0.035f, 0.06f, 0.34f, 0.07f, status);
    }

    // 再生位置の差を移動量に変換する。停止中の経過時間は移動に含めない
    private void Fly()
    {
        var clock = GetTimelineInfo(score);
        if (paused)
        {
            if (clock.Position != previous || GetTimelineInfo(route).Position != frozen)
            {
                throw new System.Exception("Timeline advanced during pause");
            }
            hold += DeltaTime;
            if (hold >= 0.3)
            {
                ResumeTimeline(route);
                ResumeTimeline(score);
                paused = false;
                resumed = true;
                Report(0, "Flight|resume");
            }
            return;
        }

        var length = GetTimelineInfo(route).Length;
        var speed = length / clock.Length;
        var now = clock.Position;
        if (now < previous)
        {
            // 周回境界をまたいだフレームを分割し、境界の手前だけに元の速度を適用する
            AdvanceTimelineDistance(route, (clock.Length - previous) * speed * phase);
            phase += 1;
            if (phase == 2)
            {
                Report(0, "Flight|fast");
                AdvanceTimelineDistance(route, now * speed * phase);
            }
            else
            {
                PauseTimeline(route);
                PauseTimeline(score);
                hold = 0;
            }
        }
        else
        {
            AdvanceTimelineDistance(route, (now - previous) * speed * phase);
            if (!resumed && now >= clock.Length / 8.0)
            {
                frozen = GetTimelineInfo(route).Position;
                PauseTimeline(score);
                PauseTimeline(route);
                hold = 0;
                paused = true;
                Report(0, "Flight|pause");
            }
        }
        previous = now;
    }

    // シークで通過した編隊・音声を再発生させずにカメラを復元し、明示停止後に再生をやり直す
    private void CheckControls()
    {
        hold += DeltaTime;
        if (phase == 3)
        {
            Report(0, "Flight|seek");
            SeekTimeline(score, GetTimelineInfo(score).Length * 0.25);
            SeekTimeline(route, GetTimelineInfo(route).Length * 0.5);
            phase = 4;
        }
        else if (phase == 4 && hold >= 0.4)
        {
            Report(0, "Flight|stop");
            StopTimeline(score);
            StopTimeline(route);
            phase = 5;
        }
        else if (phase == 5)
        {
            if (GetTimelineInfo(route).Position != 0.0 || GetTimelineInfo(score).Position != 0.0)
            {
                throw new System.Exception("Timeline stop did not reset both clocks");
            }
            Report(0, "Flight|restart");
            PlayTimeline(score);
            PlayTimeline(route);
            phase = 6;
        }
        else if (phase == 6)
        {
            StopTimeline(score);
            StopTimeline(route);
            phase = 7;
        }
        else if (phase == 7)
        {
            Report(0, "Flight|done");
            phase = 8;
            hold = 0;
        }
        else if (phase == 8 && hold >= 1.0)
        {
            previous = 0;
            resumed = false;
            phase = 0;
        }
    }

    // ID と解決済み位置を記録する。時刻はミリ秒、距離はミリメートルに統一する
    protected override void OnTimelineEvent(TimelineEvent notice)
    {
        var action = notice.Action == TimelineAction.Enter ? "enter" :
            (notice.Action == TimelineAction.Leave ? "leave" :
            (notice.Action == TimelineAction.Trigger ? "trigger" : "restore"));
        var position = ClampToInt(notice.Position * 1000.0 + 0.5, 0, 1000000);
        Report(0, "Flight|event|" + notice.TimelineId + "|" + notice.TrackId + "|" + notice.EventId +
               "|" + notice.TargetId + "|" + action + "|" + position.ToString());
    }
}
