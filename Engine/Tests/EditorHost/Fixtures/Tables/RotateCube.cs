using Cue;

[NativeBase("Native/CheckTables.h", "validation::CheckTables")]
[Script("sample.RotateCube", "Rotate Cube", 1)]
public sealed class RotateCubeBehaviour : Behaviour
{
    [Property("speed", "Speed (degrees/sec)", -36000, 36000)]
    private float speed = 90f;
    [Property("isRotating", "Rotate")]
    private bool rotating = true;

    [Property("items", "Items")] private TableRef<ItemRow> items;
    [Property("names", "Names")] private TableRef<ItemNameRow> names;
    [Property("enemies", "Enemies")] private TableRef<EnemyRow> enemies;

    [NativeCall("check")]
    private extern void Check(TableRef<ItemRow> a_items, TableRef<ItemNameRow> a_names, TableRef<EnemyRow> a_enemies);

    protected override void Start()
    {
        Check(items, names, enemies);
    }

    protected override void Update()
    {
        if (rotating)
        {
            Transform.Rotate.Y += speed * DeltaTime;
        }
    }
}
