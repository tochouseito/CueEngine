using System;
using Cue;

[Script("game.DungeonRun", "Dungeon Run", 1)]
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

    // 章の入口で確定した装備は、ゲームオーバー後の再挑戦でも変更しない
    private int entryGold = 10;
    private int entryPotions;
    private int entryExperience;
    private int entryCleared;
    private bool entryOwnsSword;
    private bool entryEquipped;
    private string entryChapter = "";
    private bool isScout;
    private Float3 spawn;

    private int chapterReward;
    private int guardsRequired;
    private int swordPrice;
    private int swordAttack;
    private int potionPrice;
    private EnemyRow enemy;
    private string swordName = "";
    private string potionName = "";
    private string salvageName = "";
    private string hitNotice = "";
    private string notice = "";

    private RunPhase phase;
    private RunPanel panel;
    private uint attempt;
    private uint attackSequence;
    private uint lastHitSound;
    private int strikeDamage;
    private float strikeRange;
    private int hp;
    private int gold;
    private int potions;
    private int experience;
    private int guardsDefeated;
    private float attackCooldown;
    private float powerCooldown;
    private bool isGuarding;
    private bool ownsSword;
    private bool swordEquipped;
    private bool hasSalvage;
    private bool hasKey;
    private bool isGateOpen;
    private bool retryPending;
    private bool checkpointSaved;
    private bool explorationIntroduced;

    protected override void Start()
    {
        // 表は開始時に読み取る。音源・案内文・シーン参照は Inspector の現在値を使う
        RequireObject(baseZone);
        var sword = GetRow(items, "short_sword");
        var potion = GetRow(items, "health_potion");
        var salvage = GetRow(items, "salvage_gear");
        enemy = GetRow(enemies, enemyKey);
        swordPrice = sword.Price;
        swordAttack = sword.Attack;
        potionPrice = potion.Price;
        swordName = GetRow(names, sword.NameKey).Ja;
        potionName = GetRow(names, potion.NameKey).Ja;
        salvageName = GetRow(names, salvage.NameKey).Ja;
        hitNotice = GetRow(names, enemy.NameKey).Ja + "の攻撃を受けた。";
        chapterReward = ClampToInt(rewardGold, 0, 1000000);
        guardsRequired = ClampToInt(requiredGuards, 1, 1000000);
        spawn = Transform.Position;
        LoadPreferences();
        if (previousChapter != "")
        {
            ReadCheckpoint();
            if (cpReady && cpLastChapter == previousChapter && (cpLegacy || cpNextScene == currentScene.Id))
            {
                entryGold = cpGold;
                entryPotions = cpPotions;
                entryExperience = cpExperience;
                entryCleared = cpCleared;
                entryOwnsSword = cpOwnsSword;
                entryEquipped = cpSwordEquipped;
                entryChapter = cpLastChapter;
                isScout = cpScout;
            }
        }
        ResetRun();
        phase = RunPhase.Briefing;
        Report(0, "DungeonRun.chapter_started " + chapter);
    }

    protected override void Update()
    {
        if (DrawSceneTransition())
        {
            return;
        }
        if (IsExhibition() && exhibitionStart.Id != "" && Input.ButtonPressed("ExhibitionRestart"))
        {
            ApplyAction(RunAction.ExhibitionRestart);
            return;
        }
        if (retryPending)
        {
            // 敗北時に X を入口へ揃えた次の Tick で Z を戻し、壁を横切る Sweep を避ける
            Transform.Position = spawn;
            ResetRun();
            Report(0, "DungeonRun.restarted");
            return;
        }

        var action = DrawRunUi();
        var clicked = action != RunAction.None;
        if (clicked)
        {
            ApplyAction(action);
        }
        else
        {
            HandleInput();
        }
        if (!CanPlay())
        {
            return;
        }

        // パネルを閉じたクリックで同時に攻撃しない。ポーズ中はクールダウンも止める
        var guarding = phase == RunPhase.Exploring && Input.ButtonDown("Guard");
        attackCooldown = MathF.Max(0f, attackCooldown - DeltaTime);
        powerCooldown = MathF.Max(0f, powerCooldown - DeltaTime);
        isGuarding = guarding;
        if (!clicked && phase == RunPhase.Exploring && !guarding && attackCooldown == 0f)
        {
            if (powerCooldown == 0f && Input.ButtonPressed("PowerAttack"))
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
            var speed = isScout ? 3.6f : 3f;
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
        if (phase != RunPhase.Exploring || !CanPlay() || !hit.IsTrigger || !IsOther(hit, baseZone))
        {
            return;
        }
        isGuarding = false;
        if (hasSalvage)
        {
            phase = RunPhase.Cleared;
            SaveClearCheckpoint();
            Report(0, "DungeonRun.cleared " + chapter);
        }
        else
        {
            phase = RunPhase.Base;
            notice = "拠点で準備しよう。";
        }
    }

    protected override void OnCollisionExit(Collision hit)
    {
        if (phase == RunPhase.Base && hit.IsTrigger && IsOther(hit, baseZone))
        {
            if (GetGuide() == OpeningGuide.Explore)
            {
                explorationIntroduced = true;
                Report(0, "DungeonRun.guide_completed");
            }
            phase = RunPhase.Exploring;
            notice = "保管庫を探索しよう。";
        }
    }

    private bool CanPlay()
    {
        return (phase == RunPhase.Base || phase == RunPhase.Exploring) &&
            panel == RunPanel.None && !IsSceneTransitioning() && !retryPending;
    }

    private int Attack() => (swordEquipped ? swordAttack : 4) + (Level() - 1) * 2;
    private int Level() => Math.Min(20, 1 + experience / 20);
    private int MaxHp() => (isScout ? 22 : 30) + (Level() - 1) * 3;

    // 参加者には参照を保持させず、呼び出した時点の状態を値で返す
    public bool CanFight() => phase == RunPhase.Exploring && CanPlay();
    public uint Attempt() => attempt;
    public uint StrikeSequence() => attackSequence;
    public int StrikeDamage() => strikeDamage;
    public float StrikeRange() => strikeRange;
    public int EnemyHp() => enemy.Hp;
    public float AttackInterval() => enemy.AttackIntervalMs / 1000f;
    public bool GateOpen() => isGateOpen;

    public bool ApplyTrap(int damage)
    {
        if (!CanFight())
        {
            return false;
        }
        notice = "床の罠でダメージを受けた。";
        LoseHealth(damage);
        return true;
    }

    private void PlayClip(AudioRef clip)
    {
        if (clip.Id != "")
        {
            PlaySound(clip);
        }
    }

    private bool CanReturnToTitle()
    {
        return title.Id != "" && (phase != RunPhase.Cleared || checkpointSaved || !CanSaveCheckpoint());
    }

    private bool CanSaveCheckpoint()
    {
        return IsChapterKey(chapter) && chapter != previousChapter && currentScene.Id != "" &&
            currentScene.Id != nextScene.Id && (previousChapter == "" || entryChapter == previousChapter);
    }

    private void BeginRetry()
    {
        if (phase == RunPhase.Defeated)
        {
            Transform.Position.X = spawn.X;
            retryPending = true;
        }
    }

    private void SaveClearCheckpoint()
    {
        if (phase != RunPhase.Cleared || checkpointSaved)
        {
            return;
        }
        if (!CanSaveCheckpoint())
        {
            notice = "タイトルからこの章へ進むと攻略を保存できます。";
            return;
        }

        var reward = Math.Min(1000000, gold + chapterReward);
        if (!WriteCheckpoint(entryCleared + 1, reward, potions, ownsSword, swordEquipped,
                             experience, isScout, chapter, nextScene.Id))
        {
            notice = "攻略を保存できません。保存を再試行してください。";
            Report(1, "DungeonRun.checkpoint_save_failed");
            return;
        }

        gold = reward;
        checkpointSaved = true;
        PlayClip(clearSound);
        if (nextScene.Id == "")
        {
            notice = "最終保管庫を踏破し、攻略を保存しました。";
            Report(0, "DungeonRun.campaign_complete");
        }
        else
        {
            notice = "攻略を保存し、次の保管庫を解放しました。";
            Report(0, "DungeonRun.next_vault_unlocked");
        }
    }

    private void Swing(bool power)
    {
        var damage = Attack();
        ++attackSequence;
        strikeDamage = power ? damage + damage / 2 : damage;
        strikeRange = (isScout ? 1.40f : 1.25f) + (power ? 0.22f : 0.0f);
        attackCooldown = power ? 0.62f : (isScout ? 0.25f : 0.34f);
        PlayClip(swingSound);
        if (power)
        {
            powerCooldown = 3f;
            notice = "強攻撃。";
        }
    }

    public void AttackPlayer()
    {
        var damage = enemy.Attack;
        if (!CanFight())
        {
            return;
        }
        if (isGuarding)
        {
            var divisor = !isScout ? 3 : 2;
            damage = Math.Max(1, damage / divisor);
            notice = "防御で受けるダメージを軽減した。";
        }
        else
        {
            notice = hitNotice;
        }
        LoseHealth(damage);
    }

    public void WarnAttack()
    {
        notice = "強い攻撃が来る。防御するか離れよう。";
    }

    public void StrikeHit()
    {
        if (lastHitSound != attackSequence)
        {
            lastHitSound = attackSequence;
            PlayClip(hitSound);
        }
    }

    private void LoseHealth(int damage)
    {
        hp = Math.Max(0, hp - damage);
        PlayClip(hurtSound);
        if (hp == 0)
        {
            phase = RunPhase.Defeated;
            panel = RunPanel.None;
            isGuarding = false;
            notice = "開始時の装備で拠点から再挑戦できます。";
            Report(0, "DungeonRun.defeated");
        }
    }

    public void GuardDefeated(int reward)
    {
        if (!CanFight())
        {
            return;
        }
        ++guardsDefeated;
        var previousMax = MaxHp();
        var award = Math.Clamp(reward, 0, 1000000);
        experience = Math.Min(1000000, experience + award);
        var healthGain = MaxHp() - previousMax;
        hp += healthGain;
        if (healthGain > 0)
        {
            notice = "レベルアップ。体力と攻撃力が上がった。";
        }
        else
        {
            notice = "番人を倒し、経験値を得た。";
        }
        Report(0, "DungeonRun.guard_defeated");
    }

    public bool CollectPotion()
    {
        if (!CanFight() || potions >= 9)
        {
            return false;
        }
        ++potions;
        PlayClip(pickupSound);
        notice = "回復薬を拾った。";
        Report(0, "DungeonRun.potion_collected");
        return true;
    }

    public bool CollectKey()
    {
        if (!CanFight() || hasKey || isGateOpen)
        {
            return false;
        }
        hasKey = true;
        PlayClip(pickupSound);
        notice = "保管庫の鍵を拾った。扉へ向かおう。";
        Report(0, "DungeonRun.key_collected");
        return true;
    }

    public bool UnlockGate()
    {
        if (!CanFight() || isGateOpen)
        {
            return false;
        }
        if (!hasKey)
        {
            notice = "封印扉を開くには保管庫の鍵が必要だ。";
            return false;
        }
        hasKey = false;
        isGateOpen = true;
        notice = "封印扉が開いた。";
        Report(0, "DungeonRun.gate_opened");
        return true;
    }

    public bool CollectSalvage()
    {
        if (!CanFight() || hasSalvage)
        {
            return false;
        }
        if (guardsDefeated < guardsRequired || (requiresKey && !isGateOpen))
        {
            return false;
        }
        hasSalvage = true;
        PlayClip(pickupSound);
        notice = "部品を回収した。";
        Report(0, "DungeonRun.salvage_collected");
        return true;
    }

    private void ResetRun()
    {
        ++attempt;
        phase = RunPhase.Base;
        panel = RunPanel.None;
        attackSequence = 0;
        lastHitSound = 0;
        strikeDamage = 0;
        strikeRange = 0.0f;
        gold = entryGold;
        potions = entryPotions;
        experience = entryExperience;
        hp = MaxHp();
        guardsDefeated = 0;
        attackCooldown = 0.0f;
        powerCooldown = 0.0f;
        isGuarding = false;
        ownsSword = entryOwnsSword;
        swordEquipped = entryEquipped;
        hasSalvage = false;
        hasKey = false;
        isGateOpen = false;
        retryPending = false;
        checkpointSaved = false;
        explorationIntroduced = false;
        notice = "拠点で準備しよう。";
    }

    private OpeningGuide GetGuide()
    {
        if (previousChapter != "" || explorationIntroduced ||
            (phase != RunPhase.Base && phase != RunPhase.Exploring))
        {
            return OpeningGuide.None;
        }
        if (!ownsSword)
        {
            return OpeningGuide.BuySword;
        }
        if (!swordEquipped)
        {
            return OpeningGuide.EquipSword;
        }
        return phase == RunPhase.Base ? OpeningGuide.Explore : OpeningGuide.None;
    }

    private void HandleInput()
    {
        var escape = Input.ButtonPressed("ReturnToTitle");
        var enter = Input.ButtonPressed("NewCampaign");
        var settings = Input.ButtonPressed("Settings");
        if (panel == RunPanel.ConfirmTitle)
        {
            if (enter)
            {
                ApplyAction(RunAction.ReturnToTitle);
            }
            else if (escape)
            {
                ApplyAction(RunAction.BackToPause);
            }
            return;
        }
        if (panel == RunPanel.PauseSettings || panel == RunPanel.Settings)
        {
            if (escape || settings)
            {
                ApplyAction(panel == RunPanel.PauseSettings ? RunAction.BackToPause : RunAction.Close);
            }
            return;
        }
        if (panel == RunPanel.Pause)
        {
            if (escape)
            {
                ApplyAction(RunAction.Resume);
            }
            else if (settings)
            {
                ApplyAction(RunAction.OpenPauseSettings);
            }
            return;
        }
        if (phase == RunPhase.Cleared || phase == RunPhase.Defeated)
        {
            if (escape && CanReturnToTitle())
            {
                ApplyAction(RunAction.ReturnToTitle);
            }
            else if (phase == RunPhase.Defeated && Input.ButtonPressed("Retry"))
            {
                ApplyAction(RunAction.Retry);
            }
            else if (enter && phase == RunPhase.Cleared && checkpointSaved && panel != RunPanel.Credits)
            {
                ApplyAction(nextScene.Id == "" ? RunAction.Credits : RunAction.NextDungeon);
            }
            return;
        }
        if (escape)
        {
            ApplyAction(panel == RunPanel.None ? RunAction.Pause : RunAction.Close);
            return;
        }
        if (settings)
        {
            ApplyAction(RunAction.Settings);
            return;
        }
        if (phase == RunPhase.Briefing)
        {
            if (enter)
            {
                ApplyAction(RunAction.Begin);
            }
            else if (previousChapter == "" && Input.ButtonPressed("SelectScout"))
            {
                ApplyAction(RunAction.ChooseScout);
            }
            return;
        }
        if (enter && panel == RunPanel.Shop && GetGuide() == OpeningGuide.BuySword)
        {
            ApplyAction(RunAction.BuySword);
            return;
        }
        if (enter && panel == RunPanel.Inventory && GetGuide() == OpeningGuide.EquipSword)
        {
            ApplyAction(RunAction.EquipSword);
            return;
        }
        if (Input.ButtonPressed("Inventory"))
        {
            ApplyAction(panel == RunPanel.Inventory ? RunAction.Close : RunAction.Inventory);
        }
        if (phase == RunPhase.Base && Input.ButtonPressed("Shop"))
        {
            ApplyAction(panel == RunPanel.Shop ? RunAction.Close : RunAction.Shop);
        }
        if (phase == RunPhase.Base && Input.ButtonPressed("Talk"))
        {
            ApplyAction(panel == RunPanel.Talk ? RunAction.Close : RunAction.Talk);
        }
        if ((panel == RunPanel.None || panel == RunPanel.Inventory) && Input.ButtonPressed("UsePotion"))
        {
            ApplyAction(RunAction.UsePotion);
        }
    }

    private void ApplyAction(RunAction action)
    {
        if (ApplyPreference(action))
        {
            return;
        }
        switch (action)
        {
        case RunAction.ChooseScout:
        case RunAction.Begin:
            if (phase == RunPhase.Briefing)
            {
                if (previousChapter == "")
                {
                    isScout = action == RunAction.ChooseScout;
                }
                hp = MaxHp();
                phase = RunPhase.Base;
                notice = "拠点で準備しよう。";
            }
            break;
        case RunAction.Inventory:
            panel = RunPanel.Inventory;
            break;
        case RunAction.Shop:
            if (phase == RunPhase.Base)
            {
                panel = RunPanel.Shop;
            }
            break;
        case RunAction.Settings:
            panel = RunPanel.Settings;
            break;
        case RunAction.Talk:
            panel = RunPanel.Talk;
            break;
        case RunAction.Pause:
        case RunAction.BackToPause:
            panel = RunPanel.Pause;
            break;
        case RunAction.OpenPauseSettings:
            panel = RunPanel.PauseSettings;
            break;
        case RunAction.ConfirmTitle:
            panel = RunPanel.ConfirmTitle;
            break;
        case RunAction.Resume:
        case RunAction.Close:
            panel = RunPanel.None;
            break;
        case RunAction.BuySword:
            if (phase == RunPhase.Base && !ownsSword && gold >= swordPrice)
            {
                gold -= swordPrice;
                ownsSword = true;
                PlayClip(purchaseSound);
                notice = "剣を購入した。所持品から装備できる。";
                Report(0, "DungeonRun.sword_purchased");
            }
            break;
        case RunAction.BuyPotion:
            if (phase == RunPhase.Base && potions < 9 && gold >= potionPrice)
            {
                gold -= potionPrice;
                ++potions;
                PlayClip(purchaseSound);
                notice = "回復薬を購入した。";
            }
            break;
        case RunAction.EquipSword:
            if (ownsSword && !swordEquipped)
            {
                swordEquipped = true;
                notice = "剣を装備した。";
                Report(0, "DungeonRun.sword_equipped");
            }
            break;
        case RunAction.UsePotion:
            if (potions > 0 && hp > 0 && hp < MaxHp())
            {
                --potions;
                hp = Math.Min(MaxHp(), hp + 12);
                notice = "体力が回復した。";
            }
            break;
        case RunAction.Retry:
            BeginRetry();
            break;
        case RunAction.SaveProgress:
            SaveClearCheckpoint();
            break;
        case RunAction.NextDungeon:
            if (phase == RunPhase.Cleared && checkpointSaved && nextScene.Id != "")
            {
                SwitchScene(nextScene);
            }
            break;
        case RunAction.Credits:
            if (phase == RunPhase.Cleared && checkpointSaved && nextScene.Id == "")
            {
                panel = RunPanel.Credits;
                Report(0, "DungeonRun.ending_shown");
            }
            break;
        case RunAction.ExhibitionRestart:
            if (IsExhibition() && exhibitionStart.Id != "")
            {
                SwitchScene(exhibitionStart);
                Report(0, "DungeonRun.exhibition_restart");
            }
            break;
        case RunAction.ReturnToTitle:
            if (CanReturnToTitle())
            {
                SwitchScene(title);
            }
            break;
        default:
            break;
        }
    }

    // cue-include Storage.cs.inc
    // cue-include Options.cs.inc
    // cue-include RunUi.cs.inc
}
