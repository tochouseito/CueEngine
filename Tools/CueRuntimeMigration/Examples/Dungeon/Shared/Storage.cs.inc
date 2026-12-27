// 旧版のチェックポイントも同じ規則で読み、Scene 間では永続化する項目だけを引き継ぐ
    private bool cpReady;
    private bool cpInvalid;
    private bool cpLegacy;
    private bool cpOwnsSword;
    private bool cpSwordEquipped;
    private bool cpScout;
    private int cpCleared;
    private int cpGold;
    private int cpPotions;
    private int cpExperience;
    private string cpLastChapter = "";
    private string cpNextScene = "";
    private bool exhibition;

    private bool IsExhibition() => exhibition;
    private uint CampaignSlot() => exhibition ? 2u : 0u;
    private uint VolumeSlot() => exhibition ? 3u : 1u;
    private bool IsChapterKey(string key) => TextRecord.IsKey(key, 40);

    private bool ValidInventory(int cleared, int money, int meds, bool owns, bool equipped, int xp)
    {
        return cleared >= 1 && cleared <= 10000 && money >= 0 && money <= 1000000 &&
               meds >= 0 && meds <= 9 && (!equipped || owns) && xp >= 0 && xp <= 1000000;
    }

    private bool IsBit(string value) => value == "0" || value == "1";

    private void ReadCheckpoint()
    {
        cpReady = false;
        cpInvalid = false;
        if (!HasSave(CampaignSlot())) return;
        cpInvalid = true;
        var text = LoadText(CampaignSlot());
        var fields = TextRecord.Count(text);
        cpLegacy = TextRecord.Field(text, 0) == "1" && fields == 6;
        if (!cpLegacy && (fields != 10 || TextRecord.Field(text, 0) != "2")) return;
        if (!IsBit(TextRecord.Field(text, 4)) || !IsBit(TextRecord.Field(text, 5))) return;
        cpCleared = TextRecord.Number(text, 1, -1);
        cpGold = TextRecord.Number(text, 2, -1);
        cpPotions = TextRecord.Number(text, 3, -1);
        cpOwnsSword = TextRecord.Field(text, 4) == "1";
        cpSwordEquipped = TextRecord.Field(text, 5) == "1";
        cpExperience = cpLegacy ? 0 : TextRecord.Number(text, 6, -1);
        if (!ValidInventory(cpCleared, cpGold, cpPotions, cpOwnsSword, cpSwordEquipped, cpExperience)) return;
        if (cpLegacy)
        {
            if (cpCleared > 2) return;
            cpScout = false;
            cpLastChapter = cpCleared == 1 ? "bronze" : "lower";
            cpNextScene = "";
        }
        else
        {
            var hero = TextRecord.Field(text, 7);
            if (hero != "vanguard" && hero != "scout") return;
            cpScout = hero == "scout";
            cpLastChapter = TextRecord.Field(text, 8);
            var next = TextRecord.Field(text, 9);
            if (!IsChapterKey(cpLastChapter) || (next != "-" && !TextRecord.IsId(next))) return;
            cpNextScene = next == "-" ? "" : next;
        }
        cpInvalid = false;
        cpReady = true;
    }

    private bool WriteCheckpoint(int cleared, int money, int meds, bool owns, bool equipped, int xp,
                                 bool scout, string last, string next)
    {
        if (!ValidInventory(cleared, money, meds, owns, equipped, xp) ||
            !IsChapterKey(last) || (next != "" && !TextRecord.IsId(next))) return false;
        return SaveText(CampaignSlot(), "2 " + cleared.ToString() + " " + money.ToString() + " " +
            meds.ToString() + (owns ? " 1" : " 0") + (equipped ? " 1 " : " 0 ") + xp.ToString() +
            (scout ? " scout " : " vanguard ") + last + " " + (next == "" ? "-" : next) + "\n");
    }
