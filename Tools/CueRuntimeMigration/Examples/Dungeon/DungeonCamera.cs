using Cue;

[Script("game.DungeonCamera", "Dungeon Camera", 1)]
public sealed class DungeonCamera : Behaviour
{
    protected override void Start()
    {
        // Scene 読込による自動選択に頼らず、このオブジェクトのカメラを選択する
        SetMainCamera();
    }

    protected override void Update()
    {
        // 姿勢の計算は Scene の親子階層に任せる
    }
}
