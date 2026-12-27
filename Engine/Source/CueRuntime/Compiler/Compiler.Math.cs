using System;
using System.Linq;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace CueRuntime;

public sealed partial class Compiler
{
    private string MathCall(InvocationExpressionSyntax call, IMethodSymbol method, Func<ExpressionSyntax, string> emit)
    {
        var key = method.ContainingType.ToDisplayString() + "." + method.Name;
        if (key is "Cue.Behaviour.RandomRange" or "Cue.Behaviour.SetRandomSeed")
        {
            var args = Arguments(call.ArgumentList, emit);
            if (method.ReturnsVoid) return "m_cueRandom.restore(" + args + ")";
            var function = method.ReturnType.SpecialType == SpecialType.System_Int32 ? "integer" : "real";
            return $"cue::script::require(m_cueRandom.{function}({args}))";
        }
        var name = key switch
        {
            "Cue.MathUtil.Length" => "length",
            "Cue.MathUtil.Dot" => "dot",
            "Cue.MathUtil.Cross" => "cross",
            "Cue.MathUtil.Normalize" => "normalize",
            "Cue.MathUtil.Lerp" => "lerp",
            "Cue.MathUtil.Radians" => "degrees_to_radians",
            "Cue.MathUtil.Degrees" => "radians_to_degrees",
            "Cue.Quaternion.AngleAxis" => "rotation_axis_angle",
            "Cue.Quaternion.Euler" => "rotation_euler_xyz",
            "Cue.Quaternion.Slerp" => "slerp",
            "Cue.Quaternion.Rotate" => "rotate",
            "Cue.Matrix4x4.Translation" => "translation_matrix",
            "Cue.Matrix4x4.Rotation" => "rotation_matrix",
            "Cue.Matrix4x4.Scale" => "scale_matrix",
            "Cue.Matrix4x4.Inverse" => "inverse",
            "Cue.Matrix4x4.TransformPoint" => "transform_point",
            "Cue.Matrix4x4.TransformDirection" => "transform_direction",
            _ => null
        };
        if (name == null) return null;
        if (call.ArgumentList.Arguments.Any(arg => arg.NameColon != null))
            throw Error(call, "数学関数は位置引数を指定してください");
        var values = call.ArgumentList.Arguments.Select(a => emit(a.Expression)).ToList();
        if (!method.IsStatic)
        {
            var owner = ((MemberAccessExpressionSyntax)call.Expression).Expression;
            values.Insert(0, emit(owner));
        }
        if (name is "rotation_axis_angle" or "transform_point" or "transform_direction") values.Reverse();
        var prefix = name == "lerp" && method.ReturnType.SpecialType == SpecialType.System_Single ?
            "std::" : "cue::math::";
        var expr = prefix + name + "(" + string.Join(", ", values) + ")";
        return name is "normalize" or "rotation_axis_angle" or "rotation_euler_xyz" or "slerp" or "rotate" or
            "rotation_matrix" or "inverse" or "transform_point" or "transform_direction" ?
            "cue::script::require(" + expr + ")" : expr;
    }
}
