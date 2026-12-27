using System;
using Cue;

[Script("game.DungeonRun", "Dungeon Run", 1)]
[NativeBase("Native/DungeonRun.h", "game::DungeonRun")]
public sealed class DungeonRun : Behaviour
{
    [Property("base", "Base zone")] private ObjectRef baseZone;
    [Property("items", "Items")] private TableRef<ItemRow> items;
    [Property("enemies", "Enemies")] private TableRef<EnemyRow> enemies;
    [Property("names", "Names")] private TableRef<ItemNameRow> names;
    [Property("pickupSound", "Pickup sound")] private AudioRef pickupSound;
    [Property("swingSound", "Swing sound")] private AudioRef swingSound;
    [Property("hitSound", "Hit sound")] private AudioRef hitSound;
    [Property("hurtSound", "Hurt sound")] private AudioRef hurtSound;
    [Property("purchaseSound", "Purchase sound")] private AudioRef purchaseSound;
    [Property("clearSound", "Clear sound")] private AudioRef clearSound;
    [Property("title", "Title scene")] private SceneRef title;
    [Property("currentScene", "This dungeon scene")] private SceneRef currentScene;
    [Property("nextScene", "Next dungeon scene")] private SceneRef nextScene;
    [Property("exhibitionStart", "Exhibition first dungeon")] private SceneRef exhibitionStart;
    [Property("chapter", "Chapter ID")] private string chapter = "bronze";
    [Property("previousChapter", "Previous chapter ID")] private string previousChapter = "";
    [Property("nameJa", "章の名前")] private string nameJa = "青銅の保管庫";
    [Property("briefJa", "章の導入文")] private string briefJa = "遺跡を探索し、整備用の歯車を拠点に持ち帰ろう。";
    [Property("rewardGold", "Clear reward")] private double rewardGold = 5.0;
    [Property("requiredGuards", "Guards required")] private double requiredGuards = 1.0;
    [Property("requiresKey", "Locked gate")] private bool requiresKey = false;
    [Property("enemyKey", "Enemy table key")] private string enemyKey = "vault_guard";

    protected override void Start()
    {
        // 前章のセーブを復元する前に、遷移先シーンと報酬の条件を確定する
        LoadTables(baseZone, items, enemies, names, enemyKey);
        SyncProperties();
        SetRewards(rewardGold, requiredGuards);
        LoadProgress();
        ResetRun();
        ShowBriefing();
        Report(0, "DungeonRun.chapter_started " + chapter);
    }

    private void SyncProperties()
    {
        // Play 中に Inspector から変更できる値を共有する。テーブルやセーブは読み直さない
        SetSounds(pickupSound, swingSound, hitSound, hurtSound, purchaseSound, clearSound);
        SetScenes(title, currentScene, nextScene, exhibitionStart);
        SetChapter(chapter, previousChapter, nameJa, briefJa, requiresKey);
    }

    protected override void Update()
    {
        SyncProperties();
        if (DrawSceneTransition())
        {
            return;
        }
        if (IsExhibition() && HasRestartScene() && Input.ButtonPressed("ExhibitionRestart"))
        {
            RestartExhibition();
            return;
        }
        if (RetryPending())
        {
            // 敗北時に X を入口へ揃えた次の Tick で Z を戻し、壁を横切る Sweep を避ける
            RestoreSpawn();
            ResetRun();
            Report(0, "DungeonRun.restarted");
            return;
        }

        var clicked = ApplyUiAction();
        if (!clicked)
        {
            HandleInput();
        }
        if (!CanPlay())
        {
            return;
        }

        // パネルを閉じたクリックで同時に攻撃しない。ポーズ中はクールダウンも止める
        var guarding = Exploring() && Input.ButtonDown("Guard");
        AdvanceCombat(DeltaTime, guarding);
        if (!clicked && Exploring() && !guarding && StrikeReady())
        {
            if (PowerReady() && Input.ButtonPressed("PowerAttack"))
            {
                Swing(true);
            }
            else if (Input.ButtonPressed("Attack"))
            {
                Swing(false);
            }
        }

        var movement = Input.Vector("Move");
        if (movement.X != 0f || movement.Y != 0f)
        {
            var speed = IsScout() ? 3.6f : 3f;
            var length = MathF.Sqrt(movement.X * movement.X + movement.Y * movement.Y);
            var distance = (guarding ? speed * 0.55f : speed) * DeltaTime / MathF.Max(1f, length);
            Transform.Translate(movement.X * distance, 0f, -movement.Y * distance);
        }
    }

    protected override void OnCollisionEnter(Collision hit)
    {
        ReturnToBase(hit);
    }

    protected override void OnCollisionStay(Collision hit)
    {
        // ポーズ中に拠点と重なっていた場合は再開時に帰還を判定する
        ReturnToBase(hit);
    }

    private void ReturnToBase(Collision hit)
    {
        if (!Exploring() || !CanPlay() || !hit.IsTrigger || !IsOther(hit, baseZone))
        {
            return;
        }
        SyncProperties();
        LowerGuard();
        if (HasSalvage())
        {
            MarkCleared();
            SaveClearCheckpoint();
            Report(0, "DungeonRun.cleared " + chapter);
        }
        else
        {
            EnterBase();
        }
    }

    protected override void OnCollisionExit(Collision hit)
    {
        if (AtBase() && hit.IsTrigger && IsOther(hit, baseZone))
        {
            SyncProperties();
            if (GuidingExit())
            {
                CompleteGuide();
                Report(0, "DungeonRun.guide_completed");
            }
            EnterVault();
        }
    }

    // テーブル、UI、保存、敵との共有状態は同じネイティブインスタンスに保持する
    [NativeCall("load_tables")]
    private extern void LoadTables(ObjectRef zone, TableRef<ItemRow> itemTable, TableRef<EnemyRow> enemyTable,
                                   TableRef<ItemNameRow> textTable, string key);

    [NativeCall("set_sounds")]
    private extern void SetSounds(AudioRef pickup, AudioRef swing, AudioRef hit, AudioRef hurt, AudioRef purchase,
                                  AudioRef clear);

    [NativeCall("set_scenes")] private extern void SetScenes(SceneRef menu, SceneRef current, SceneRef next, SceneRef first);
    [NativeCall("set_chapter")]
    private extern void SetChapter(string id, string previous, string name, string text, bool locked);
    [NativeCall("set_rewards")] private extern void SetRewards(double reward, double count);
    [NativeCall("load_progress")] private extern void LoadProgress();
    [NativeCall("reset_run")] private extern void ResetRun();
    [NativeCall("show_briefing")] private extern void ShowBriefing();
    [NativeCall("draw_scene_transition")] private extern bool DrawSceneTransition();
    [NativeCall("is_exhibition")] private extern bool IsExhibition();
    [NativeCall("has_restart_scene")] private extern bool HasRestartScene();
    [NativeCall("restart_exhibition")] private extern void RestartExhibition();
    [NativeCall("retry_pending")] private extern bool RetryPending();
    [NativeCall("restore_spawn")] private extern void RestoreSpawn();
    [NativeCall("apply_ui_action")] private extern bool ApplyUiAction();
    [NativeCall("handle_input")] private extern void HandleInput();
    [NativeCall("can_play")] private extern bool CanPlay();
    [NativeCall("exploring")] private extern bool Exploring();
    [NativeCall("advance_combat")] private extern void AdvanceCombat(float seconds, bool guard);
    [NativeCall("strike_ready")] private extern bool StrikeReady();
    [NativeCall("power_ready")] private extern bool PowerReady();
    [NativeCall("swing")] private extern void Swing(bool power);
    [NativeCall("is_scout")] private extern bool IsScout();
    [NativeCall("lower_guard")] private extern void LowerGuard();
    [NativeCall("has_salvage")] private extern bool HasSalvage();
    [NativeCall("mark_cleared")] private extern void MarkCleared();
    [NativeCall("save_clear_checkpoint")] private extern void SaveClearCheckpoint();
    [NativeCall("enter_base")] private extern void EnterBase();
    [NativeCall("at_base")] private extern bool AtBase();
    [NativeCall("guiding_exit")] private extern bool GuidingExit();
    [NativeCall("complete_guide")] private extern void CompleteGuide();
    [NativeCall("enter_vault")] private extern void EnterVault();
}
