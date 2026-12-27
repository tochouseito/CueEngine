using System;
using System.Collections.Generic;
using System.Globalization;
using System.Linq;
using System.Text.RegularExpressions;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace CueRuntime;

public sealed partial class Compiler
{
    private readonly HashSet<string> previousIds = new(StringComparer.Ordinal);

    // 保存時の衝突はコード生成前に診断する。配列を含め型ごとに最大 32 項目
    private (string info, bool readOnly) PropertyPresentation(IFieldSymbol field, SyntaxNode node, string id, int count)
    {
        var options = field.GetAttributes().Single().NamedArguments.ToDictionary(p => p.Key, p => p.Value.Value);
        string Label(string key)
        {
            if (!options.TryGetValue(key, out var value))
                return "";
            if (value is not string text || Utf8.GetByteCount(text) > 256 || text.Any(c => c < 32 || c == 127))
                throw Error(node, "Property の " + key + " を 256 バイト以内の 1 行で指定してください");
            return text;
        }
        var previous = Label("Formerly");
        var hidden = options.GetValueOrDefault("Hidden") is true;
        var readOnly = options.GetValueOrDefault("ReadOnly") is true;
        for (var index = 0; index < Math.Max(count, 1); ++index)
        {
            var suffix = count > 0 ? "_" + index : "";
            var key = id + suffix;
            if (!Regex.IsMatch(key, @"\A[A-Za-z][A-Za-z0-9_-]{0,127}\z") ||
                previousIds.Contains(key) || !propertyIds.Add(key) || propertyIds.Count > 32)
                throw Error(node, "Property ID が無効・重複または項目上限を超えています " + key);
            if (previous.Length == 0)
                continue;
            var old = previous + suffix;
            if (!Regex.IsMatch(old, @"\A[A-Za-z][A-Za-z0-9_-]{0,127}\z") ||
                propertyIds.Contains(old) || !previousIds.Add(old))
                throw Error(node, "Formerly に指定した旧 ID が無効または重複しています " + old);
        }
        var heading = Label("Heading");
        var description = Label("Description");
        var info = heading.Length + description.Length + previous.Length == 0 && !hidden
            ? "{}"
            : $"{{{TextLiteral(heading)}, {TextLiteral(description)}, {TextLiteral(previous)}, {(hidden ? "true" : "false")}}}";
        return (info, readOnly);
    }

    // 型の既定値も配列の各初期値も、Scene の double で精度を失う場合は受け付けない
    private string PropertyBounds(ITypeSymbol type, SyntaxNode field, object[] metadata, ExpressionSyntax initial)
    {
        if (!IsNumber(type))
        {
            if (metadata.Length == 4)
                throw Error(field, "数値型の項目だけに範囲を指定できます");
            return "{}";
        }
        var number = initial == null ? 0 : Convert.ToDouble(model.GetConstantValue(initial).Value, CultureInfo.InvariantCulture);
        if (type.SpecialType == SpecialType.System_Single)
            number = (float)number;
        if (!double.IsFinite(number) || (IsInteger(type) && Math.Abs(number) > 9007199254740991d))
            throw Error(field, "プロパティの初期値を精度を保って保存できません");
        if (metadata.Length != 4)
            return "{}";
        var min = (double)metadata[2];
        var max = (double)metadata[3];
        if (min > number || number > max)
            throw Error(field, "プロパティの初期値が範囲外です");
        return "{" + Number(min, field) + ", " + Number(max, field) + "}";
    }

    // 配列の長さと要素 ID は宣言時に確定する。初期化子内のユーザーコードは実行しない
    private void ArrayProperty(FieldDeclarationSyntax field, VariableDeclaratorSyntax variable, IFieldSymbol symbol,
                               IArrayTypeSymbol array)
    {
        var element = array.ElementType;
        if (array.Rank != 1 || (!IsNumber(element) && element.SpecialType != SpecialType.System_Boolean))
            throw Error(field, "Inspector の配列は数値または bool の一次元配列です");
        var source = variable.Initializer?.Value;
        var initializer = source switch
        {
            ArrayCreationExpressionSyntax explicitArray => explicitArray.Initializer,
            ImplicitArrayCreationExpressionSyntax implicitArray => implicitArray.Initializer,
            InitializerExpressionSyntax elements => elements,
            _ => null
        };
        var count = initializer?.Expressions.Count ?? 0;
        if (initializer == null && source is ArrayCreationExpressionSyntax declaration &&
            model.GetConstantValue(declaration.Type.RankSpecifiers.Single().Sizes.Single()).Value is int size)
            count = size;
        if (count < 1 || count > 32)
            throw Error(field, "Inspector の配列は 1～32 要素の固定長で初期化してください");
        var meta = Metadata(symbol, "Property", field);
        var id = (string)meta[0];
        var presentation = PropertyPresentation(symbol, field, id, count);
        var values = new List<string>();
        var bounds = "{}";
        for (var i = 0; i < count; ++i)
        {
            var initial = initializer?.Expressions[i];
            if (initial != null && !model.GetConstantValue(initial).HasValue)
                throw Error(initial, "Inspector 配列の初期値は定数を指定してください");
            bounds = PropertyBounds(element, field, meta, initial);
            values.Add(initial == null ? "{}" : Expression(initial));
        }
        var name = FieldName(variable.Identifier);
        var type = $"std::array<{CppType(element, field)}, {count}>";
        var defaults = type + "{{" + string.Join(", ", values) + "}}";
        Line(field);
        output.AppendLine($"    {type} {name} = {defaults};");
        properties.Add($"::cue::detail::register_script_array(cueRegistration, {TextLiteral(id)}, " +
                       $"&cueScriptType::{name}, {defaults}, {TextLiteral((string)meta[1])}, {bounds}, " +
                       $"{presentation.info}, {(presentation.readOnly ? "true" : "false")});");
    }
}
