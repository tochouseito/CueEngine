using Cue;

[Script("test.Diagnostic", "Script diagnostic", 1)]
public sealed class ScriptDiagnostic : Behaviour
{
    private int[] values = new int[1];

    private int Read(int index) => values[index];

    private void Apply()
    {
        values[0] = Read(2);
    }

    protected override void Update()
    {
        Apply();
    }
}
