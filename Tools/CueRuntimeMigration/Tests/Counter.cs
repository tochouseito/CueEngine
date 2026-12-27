using Cue;

[NativeBase("Native/Counter.h", "migration::Counter")]
[Script("test.Counter", "Counter", 1)]
public sealed class Counter : Behaviour
{
    private enum Initial
    {
        [Option("empty", "Empty")] Empty,
        [Option("one", "One")] One
    }

    [Property("sound", "Sound")] private AudioRef sound;
    [Property("scene", "Scene")] private SceneRef scene;
    [Property("items", "Items")] private TableRef<ItemRow> items;
    [Property("names", "Names")] private TableRef<ItemNameRow> names;
    [Property("enemies", "Enemies")] private TableRef<EnemyRow> enemies;
    [Property("initial", "Initial")] private Initial initial = Initial.One;

    [NativeCall("configure")]
    private extern void Configure(AudioRef sound, SceneRef scene, TableRef<ItemRow> items,
                                  TableRef<ItemNameRow> names, TableRef<EnemyRow> enemies, int initial);

    [NativeCall("increment")] private extern int Increment();
    [NativeCall("add")] private extern void Add(int n);
    [NativeCall("hit")] private extern void Hit(Collision hit);

    protected override void Start()
    {
        Configure(sound, scene, items, names, enemies, (int)initial);
    }

    protected override void Update()
    {
        int amount = Increment();
        Add(amount);
    }

    protected override void OnCollisionEnter(Collision hit)
    {
        Hit(hit);
    }
}
