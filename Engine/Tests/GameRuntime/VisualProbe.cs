using Cue;

// Inspector で 4 種類の参照を設定する。Slot 番号は 0 始まり
[Script("test.VisualProbe", "Visual probe", 1)]
public sealed class VisualProbe : Behaviour
{
    [Property("lamp", "Point light")]
    private ObjectRef lamp;
    [Property("target", "Model object")]
    private ObjectRef target;
    [Property("model", "Model")]
    private ModelRef model;
    [Property("paint", "Second material")]
    private MaterialRef paint;
    private bool requested;

    protected override void Start()
    {
        SetPointLight(lamp, new Float3(1f, 0.5f, 0f), 5f, 8f);
        ReplaceModel(target, model);
    }

    protected override void Update()
    {
        if (Input.WasPressed(GameKey.Space))
        {
            CancelModelChange(target);
        }
        if (!requested && ModelStatus(target) == 4)
        {
            SetMaterialSlot(target, 1, paint);
            requested = true;
        }
        if (MaterialSlotStatus(target, 1) == 4 && Input.WasPressed(GameKey.C))
        {
            ClearMaterialSlot(target, 1);
        }
    }
}
