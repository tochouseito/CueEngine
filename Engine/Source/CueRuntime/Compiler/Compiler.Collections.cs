using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace CueRuntime;

public sealed partial class Compiler
{
    // 型の正本は Roslyn。Script 専用の実体型だけを C++ に生成し、別インスタンスへ Handle を持ち出さない
    private readonly Dictionary<string, INamedTypeSymbol> userTypes = new(StringComparer.Ordinal);
    private readonly SortedSet<string> objectTypes = new(StringComparer.Ordinal);
    private readonly List<string> objectRoots = new();
    private bool usesObjects => objectTypes.Count != 0;
    private bool usesManagedHeap => usesState || usesObjects;

    private static string CollectionKind(ITypeSymbol type) => type switch
    {
        IArrayTypeSymbol => "Array",
        INamedTypeSymbol named when named.ContainingNamespace?.ToDisplayString() == "System.Collections.Generic" &&
            named.Name is "List" or "Dictionary" or "KeyValuePair" => named.Name,
        _ => null
    };

    private bool DataType(ITypeSymbol type) => type != null && userTypes.ContainsKey(type.ToDisplayString());
    private bool ObjectType(ITypeSymbol type) => CollectionKind(type) is "Array" or "List" or "Dictionary" ||
        (DataType(type) && type.IsReferenceType);

    private string DataName(INamedTypeSymbol symbol, SyntaxNode at)
    {
        if (symbol.DeclaringSyntaxReferences.FirstOrDefault()?.GetSyntax() is not TypeDeclarationSyntax declaration)
            throw Error(at, "データ型の宣言が見つかりません");
        return "Data_" + Identifier(declaration.Identifier);
    }

    private string CollectionStorage(ITypeSymbol type, SyntaxNode at)
    {
        string Element(ITypeSymbol item)
        {
            if (item.ToDisplayString() == "Cue.State")
                throw Error(at, "別ヒープの State は格納できません。ユーザー定義クラスを使用してください");
            return CppType(item, at);
        }

        if (type is IArrayTypeSymbol array)
        {
            if (array.Rank != 1) throw Error(at, "一次元配列またはジャグ配列を使用してください");
            return $"cue::ManagedArray<{Element(array.ElementType)}>";
        }
        var named = (INamedTypeSymbol)type;
        var args = named.TypeArguments;
        switch (CollectionKind(type))
        {
        case "List":
            return $"cue::ManagedList<{Element(args[0])}>";
        case "Dictionary":
            if (!IsInteger(args[0]) && args[0].SpecialType is not (SpecialType.System_String or SpecialType.System_Boolean))
                throw Error(at, "Dictionary のキーには整数、bool または string を使用してください");
            return $"cue::ManagedDictionary<{Element(args[0])}, {Element(args[1])}>";
        case "KeyValuePair":
            return $"std::pair<{Element(args[0])}, {Element(args[1])}>";
        default:
            return DataName(named, at);
        }
    }

    private string CollectionType(ITypeSymbol type, SyntaxNode at)
    {
        var native = CollectionStorage(type, at);
        return ObjectType(type) ? $"cue::ManagedHandle<{native}>" : native;
    }

    private static bool FixedArray(ISymbol symbol) => symbol is IFieldSymbol { Type: IArrayTypeSymbol } &&
        symbol.GetAttributes().Any(a => a.AttributeClass?.ToDisplayString() == "Cue.PropertyAttribute");

    private bool FixedArray(ExpressionSyntax expression) => FixedArray(model.GetSymbolInfo(expression).Symbol);

    private static IEnumerable<ISymbol> DataMembers(INamedTypeSymbol symbol) =>
        symbol.GetMembers().Where(m => !m.IsImplicitlyDeclared && m is IFieldSymbol or IPropertySymbol);

    private static ITypeSymbol MemberType(ISymbol member) =>
        member is IFieldSymbol field ? field.Type : ((IPropertySymbol)member).Type;

    private void PrepareCollections(ClassDeclarationSyntax script)
    {
        var seen = new HashSet<string>(StringComparer.Ordinal);
        void Discover(ITypeSymbol type, SyntaxNode at)
        {
            if (type == null || type.TypeKind == TypeKind.Error || !seen.Add(type.ToDisplayString())) return;
            if (CollectionKind(type) != null)
            {
                if (type is IArrayTypeSymbol array)
                    Discover(array.ElementType, at);
                else
                    foreach (var arg in ((INamedTypeSymbol)type).TypeArguments) Discover(arg, at);
            }
            else if (type is INamedTypeSymbol data && data.TypeKind is TypeKind.Class or TypeKind.Struct &&
                data.BaseType?.ToDisplayString() != "Cue.Behaviour" &&
                data.DeclaringSyntaxReferences.FirstOrDefault()?.GetSyntax() is TypeDeclarationSyntax declaration &&
                !System.IO.Path.GetFileName(declaration.SyntaxTree.FilePath).StartsWith("Contract.", StringComparison.Ordinal))
            {
                if (data.IsGenericType || data.IsStatic || data.IsRecord || data.DeclaringSyntaxReferences.Length != 1 ||
                    data.BaseType?.SpecialType is not (SpecialType.System_Object or SpecialType.System_ValueType) ||
                    data.Interfaces.Length != 0 || declaration.Members.Any(m =>
                        m is not (FieldDeclarationSyntax or PropertyDeclarationSyntax)))
                    throw Error(at, "データ型は継承のないフィールドまたは自動プロパティだけの class / struct にしてください");
                if (userTypes.Values.Any(t => t.Name == data.Name)) throw Error(at, "同名のデータ型は併用できません");
                userTypes.Add(type.ToDisplayString(), data);
                foreach (var member in DataMembers(data))
                {
                    var syntax = member.DeclaringSyntaxReferences[0].GetSyntax();
                    if (member.IsStatic || member is IPropertySymbol property &&
                        (property.IsIndexer || property.GetMethod == null || property.SetMethod == null ||
                         syntax is not PropertyDeclarationSyntax { AccessorList: { } accessors } ||
                         accessors.Accessors.Any(a => a.Body != null || a.ExpressionBody != null)))
                        throw Error(at, "インスタンスフィールドまたは get/set の自動プロパティを使用してください");
                    if (MemberType(member).ToDisplayString() == "Cue.State")
                        throw Error(at, "ユーザー定義型から別ヒープの State への参照は未対応です");
                    Discover(MemberType(member), at);
                }
            }
            else return;
            if (ObjectType(type)) objectTypes.Add(CollectionStorage(type, at));
        }

        foreach (var variable in script.DescendantNodes().OfType<VariableDeclaratorSyntax>())
        {
            var symbol = model.GetDeclaredSymbol(variable);
            if (FixedArray(symbol)) continue;
            if (symbol is ILocalSymbol local) Discover(local.Type, variable);
            if (symbol is IFieldSymbol field && field.ContainingType.BaseType?.ToDisplayString() == "Cue.Behaviour")
            {
                Discover(field.Type, variable);
                if (ObjectType(field.Type) || DataType(field.Type))
                    objectRoots.Add(FieldName(variable.Identifier));
            }
        }
        foreach (var creation in script.DescendantNodes().OfType<ExpressionSyntax>().Where(e =>
            e is BaseObjectCreationExpressionSyntax or ArrayCreationExpressionSyntax or ImplicitArrayCreationExpressionSyntax))
        {
            if (creation.Ancestors().OfType<VariableDeclaratorSyntax>().Any(v => FixedArray(model.GetDeclaredSymbol(v)))) continue;
            Discover(model.GetTypeInfo(creation).Type, creation);
        }
        foreach (var method in script.Members.OfType<MethodDeclarationSyntax>())
        {
            var signature = model.GetDeclaredSymbol(method);
            foreach (var item in signature.Parameters.Select(p => p.Type).Append(signature.ReturnType))
            {
                Discover(item, method);
                if ((DataType(item) || CollectionKind(item) != null) && signature.DeclaredAccessibility != Accessibility.Private)
                    throw Error(method, "ユーザー定義型とコレクションの受け渡しは同じ Script の private メソッドに限定されます");
            }
        }
    }

    private void EmitCollections(ClassDeclarationSyntax script)
    {
        foreach (var data in userTypes.Values) output.AppendLine($"    struct {DataName(data, script)};");
        var emitted = new HashSet<string>(StringComparer.Ordinal);
        void Emit(INamedTypeSymbol data)
        {
            if (!emitted.Add(data.ToDisplayString())) return;
            var members = DataMembers(data).ToArray();
            foreach (var child in members.Select(MemberType).OfType<INamedTypeSymbol>())
            {
                if (child.IsValueType && DataType(child)) Emit(child);
            }
            var name = DataName(data, script);
            output.AppendLine($"    struct {name} final\n    {{");
            var traced = new List<string>();
            foreach (var member in members)
            {
                var syntax = member.DeclaringSyntaxReferences[0].GetSyntax();
                var id = syntax is PropertyDeclarationSyntax p ? p.Identifier : ((VariableDeclaratorSyntax)syntax).Identifier;
                var initial = syntax is PropertyDeclarationSyntax prop ? prop.Initializer : ((VariableDeclaratorSyntax)syntax).Initializer;
                var field = "field_" + Identifier(id);
                var value = "{}";
                if (initial != null && !initial.Value.IsKind(SyntaxKind.NullLiteralExpression))
                {
                    var source = model.Compilation.GetSemanticModel(initial.SyntaxTree);
                    var constant = source.GetConstantValue(initial.Value);
                    if (!constant.HasValue || data.IsValueType) throw Error(initial, "クラスの初期値は定数を使用してください");
                    value = " = " + Constant(constant.Value, initial.Value);
                }
                output.AppendLine($"        {CppType(MemberType(member), syntax)} {field}{value};");
                if (ObjectType(MemberType(member)) || DataType(MemberType(member))) traced.Add(field);
            }
            output.AppendLine("        /// @brief 値に含まれる参照だけを列挙する");
            output.AppendLine("        void trace([[maybe_unused]] const auto &a_mark) const noexcept\n        {");
            foreach (var field in traced) output.AppendLine($"            cue::trace_managed(a_mark, {field});");
            output.AppendLine("        }");
            if (data.IsValueType)
                output.AppendLine($"        bool operator==(const {name} &) const = default;");
            output.AppendLine("    };");
        }
        foreach (var data in userTypes.Values) Emit(data);
        if (!usesObjects) return;
        output.AppendLine($"    cue::ManagedObjectHeap<{string.Join(", ", objectTypes)}> m_cueObjects;");
    }

    private void CollectionScope(string trim)
    {
        if (!usesObjects) return;
        output.AppendLine("        auto cueObjectScope = m_cueObjects.scope([this]([[maybe_unused]] const auto &a_mark) noexcept");
        output.AppendLine("        {");
        foreach (var field in objectRoots) output.AppendLine($"            cue::trace_managed(a_mark, {field});");
        output.AppendLine($"        }}{trim});");
    }

    private string NewCollection(ExpressionSyntax expression, ITypeSymbol type)
    {
        // フィールド初期化中のラムダは [this]、関数内では現在のローカルも借用する
        var capture = expression.Ancestors().OfType<FieldDeclarationSyntax>().Any() ? "this" : "&";
        var target = CollectionStorage(type, expression);
        var kind = CollectionKind(type);
        string size = "";
        InitializerExpressionSyntax initializer = null;
        switch (expression)
        {
        case BaseObjectCreationExpressionSyntax item:
            initializer = item.Initializer;
            var args = item.ArgumentList?.Arguments ?? default;
            if (args.Count != 0)
            {
                if (args.Count != 1 || kind is not ("List" or "Dictionary") ||
                    model.GetTypeInfo(args[0].Expression).ConvertedType?.SpecialType != SpecialType.System_Int32)
                    throw Error(item, "List / Dictionary の容量以外のコンストラクター引数は未対応です");
                size = Expression(args[0].Expression);
            }
            break;
        case ArrayCreationExpressionSyntax array:
            initializer = array.Initializer;
            var length = array.Type.RankSpecifiers.First().Sizes.Single();
            if (length is not OmittedArraySizeExpressionSyntax) size = Expression(length);
            break;
        case ImplicitArrayCreationExpressionSyntax array:
            initializer = array.Initializer;
            break;
        case InitializerExpressionSyntax init:
            initializer = init;
            break;
        default:
            throw Error(expression, "コレクションの初期化式を指定してください");
        }
        if (kind == "Array" && size == "") size = initializer.Expressions.Count.ToString(System.Globalization.CultureInfo.InvariantCulture);
        var create = type.IsValueType ? target + "{}" : $"m_cueObjects.create<{target}>({size})";
        if (initializer == null || initializer.Expressions.Count == 0) return create;
        var name = "cueNew" + expression.SpanStart;
        var setup = new StringBuilder($"([{capture}]() {{ auto {name} = {create}; ");
        var value = type.IsValueType ? name : $"m_cueObjects.get({name})";
        var index = 0;
        foreach (var child in initializer.Expressions)
        {
            if (kind == "Array")
                setup.Append($"{value}.set({index++}, {Expression(child)}); ");
            else if (kind == "List")
                setup.Append($"{value}.add({Expression(child)}); ");
            else if (kind == "Dictionary" && child is InitializerExpressionSyntax pair && pair.Expressions.Count == 2)
                setup.Append($"{{ auto key = {Expression(pair.Expressions[0])}; {value}.add(key, {Expression(pair.Expressions[1])}); }} ");
            else if (kind == "Dictionary" && child is AssignmentExpressionSyntax entry &&
                     entry.Left is ImplicitElementAccessSyntax subscript)
                setup.Append($"{{ auto key = {Expression(subscript.ArgumentList.Arguments.Single().Expression)}; " +
                             $"{value}.set(key, {Expression(entry.Right)}); }} ");
            else if (child is AssignmentExpressionSyntax a && a.Left is IdentifierNameSyntax member && DataType(type))
                setup.Append($"{value}.field_{Identifier(member.Identifier)} = {Expression(a.Right)}; ");
            else throw Error(child, "未対応の初期化子です");
        }
        return setup.Append($"return {name}; }}())").ToString();
    }

    private string CollectionExpression(ExpressionSyntax expression)
    {
        var info = model.GetTypeInfo(expression);
        var type = info.Type ?? info.ConvertedType;
        if (expression.IsKind(SyntaxKind.NullLiteralExpression) && ObjectType(type))
            return CollectionType(type, expression) + "{}";
        if (expression.IsKind(SyntaxKind.DefaultLiteralExpression) || expression is DefaultExpressionSyntax)
        {
            if (DataType(type) || ObjectType(type)) return CollectionType(type, expression) + "{}";
        }
        if (expression is BinaryExpressionSyntax binary && binary.OperatorToken.Text is "==" or "!=")
        {
            var other = binary.Left.IsKind(SyntaxKind.NullLiteralExpression) ? binary.Right : binary.Left;
            var compared = model.GetTypeInfo(other).Type;
            if (ObjectType(compared) && (binary.Left.IsKind(SyntaxKind.NullLiteralExpression) ||
                binary.Right.IsKind(SyntaxKind.NullLiteralExpression)))
                return $"({Expression(other)} {binary.OperatorToken.Text} {CollectionType(compared, binary)}{{}})";
        }
        if (expression is BaseObjectCreationExpressionSyntax or ArrayCreationExpressionSyntax or
            ImplicitArrayCreationExpressionSyntax or InitializerExpressionSyntax && (ObjectType(type) || DataType(type)))
            return NewCollection(expression, type);
        if (expression is ElementAccessExpressionSyntax element && CollectionKind(model.GetTypeInfo(element.Expression).Type) != null)
        {
            var index = Expression(element.ArgumentList.Arguments.Single().Expression);
            var owner = Expression(element.Expression);
            return FixedArray(element.Expression) ? $"{owner}.at({index})" : $"m_cueObjects.get({owner}).at({index})";
        }
        if (expression is MemberAccessExpressionSyntax access)
        {
            var target = model.GetTypeInfo(access.Expression).Type;
            var name = Identifier(access.Name.Identifier);
            if (DataType(target))
            {
                var source = Expression(access.Expression);
                return (target.IsValueType ? source : $"m_cueObjects.get({source})") + ".field_" + name;
            }
            switch (CollectionKind(target))
            {
            case "Array" when name == "Length":
                if (FixedArray(access.Expression))
                    return $"static_cast<std::int32_t>({Expression(access.Expression)}.size())";
                return $"m_cueObjects.get({Expression(access.Expression)}).count()";
            case "List" or "Dictionary" when name == "Count":
                return $"m_cueObjects.get({Expression(access.Expression)}).count()";
            case "KeyValuePair" when name is "Key" or "Value":
                return Expression(access.Expression) + (name == "Key" ? ".first" : ".second");
            }
        }
        return null;
    }

    // 添字と受け手は右辺より先に一度だけ評価する。List の内部ポインターは呼び出しをまたいで持たない
    private bool CollectionAssignment(AssignmentExpressionSyntax assignment, string indent)
    {
        var left = assignment.Left;
        var type = model.GetTypeInfo(left).Type;
        if (FixedArray(left)) throw Error(left, "Inspector の固定長配列は要素単位で更新してください");
        if (usesObjects && (ObjectType(type) || DataType(type)))
            output.AppendLine(indent + "m_cueObjects.references_changed();");
        if (left is not ElementAccessExpressionSyntax element || FixedArray(element.Expression) ||
            CollectionKind(model.GetTypeInfo(element.Expression).Type) == null) return false;
        var op = assignment.OperatorToken.Text;
        if (op is not ("=" or "+=" or "-=" or "*=" or "/=")) throw Error(assignment, "未対応の添字代入です");
        output.AppendLine(indent + "{");
        output.AppendLine($"{indent}    const auto cueOwner = {Expression(element.Expression)};");
        output.AppendLine($"{indent}    const auto cueIndex = {Expression(element.ArgumentList.Arguments.Single().Expression)};");
        var value = Expression(assignment.Right);
        if (op != "=")
        {
            output.AppendLine($"{indent}    const auto cuePrevious = m_cueObjects.get(cueOwner).at(cueIndex);");
            value = IsInteger(type) ? IntegerOperation(type, op[..1], "cuePrevious", value, assignment) :
                $"cuePrevious {op[..1]} ({value})";
        }
        output.AppendLine($"{indent}    auto cueResult = {value};");
        output.AppendLine($"{indent}    m_cueObjects.get(cueOwner).set(cueIndex, std::move(cueResult));");
        output.AppendLine(indent + "}");
        return true;
    }

    private string CollectionCall(InvocationExpressionSyntax invocation)
    {
        if (invocation.Expression is not MemberAccessExpressionSyntax access) return null;
        var kind = CollectionKind(model.GetTypeInfo(access.Expression).Type);
        if (kind is not ("List" or "Dictionary")) return null;
        var args = invocation.ArgumentList.Arguments;
        var method = (IMethodSymbol)model.GetSymbolInfo(invocation).Symbol;
        if (args.Any(a => a.NameColon != null) || method.IsExtensionMethod)
            throw Error(invocation, "コレクションには位置引数を指定してください");
        var operation = method.Name switch
        {
            "Add" => "add",
            "Clear" => "clear",
            "Contains" => "contains",
            "ContainsKey" => "contains_key",
            "IndexOf" when args.Count == 1 => "index_of",
            "TryGetValue" => "try_get_value",
            "TryAdd" => "try_add",
            "Remove" when args.Count == 1 => "remove",
            "RemoveAt" => "remove_at",
            _ => throw Error(invocation, "未対応のコレクション操作です " + method.Name)
        };
        var receiver = Expression(access.Expression);
        var readOnly = operation is "contains" or "contains_key" or "index_of";
        var heap = readOnly ? "get" : "edit";
        var sequence = new StringBuilder($"([&]() {{ const auto cueTarget = {receiver}; ");
        var values = new List<string>();
        foreach (var arg in args)
        {
            if (arg.RefKindKeyword.IsKind(SyntaxKind.OutKeyword))
            {
                if (arg.Expression is DeclarationExpressionSyntax declaration &&
                    declaration.Designation is SingleVariableDesignationSyntax variable)
                    values.Add("local_" + Identifier(variable.Identifier));
                else if (arg.Expression is IdentifierNameSyntax id && model.GetSymbolInfo(id).Symbol is ILocalSymbol or IFieldSymbol)
                    values.Add(Expression(id));
                else throw Error(arg, "out にはローカル変数またはフィールドを指定してください");
                continue;
            }
            var temp = "cueValue" + values.Count;
            sequence.Append($"auto {temp} = {Expression(arg.Expression)}; ");
            values.Add("std::move(" + temp + ")");
        }
        return sequence.Append($"return m_cueObjects.{heap}(cueTarget).{operation}({string.Join(", ", values)}); }}())").ToString();
    }

    private bool CollectionStatement(StatementSyntax statement, string indent)
    {
        // out var は if の外からも参照できるので先に宣言する。子ブロックでの二重宣言は避ける
        foreach (var declaration in statement.DescendantNodes(n => n == statement || n is not StatementSyntax)
            .OfType<DeclarationExpressionSyntax>())
        {
            if (declaration.Designation is SingleVariableDesignationSyntax variable &&
                model.GetDeclaredSymbol(variable) is ILocalSymbol local)
                output.AppendLine($"{indent}{CppType(local.Type, declaration)} local_{Identifier(variable.Identifier)}{{}};");
        }
        if (statement is not ForEachStatementSyntax loop) return false;
        var name = "local_" + Identifier(loop.Identifier);
        if (FixedArray(loop.Expression))
        {
            output.AppendLine($"{indent}for (const auto {name} : {Expression(loop.Expression)})");
            Block(loop.Statement, indent);
            return true;
        }
        if (CollectionKind(model.GetTypeInfo(loop.Expression).Type) is not ("Array" or "List" or "Dictionary") ||
            !loop.AwaitKeyword.IsKind(SyntaxKind.None))
            throw Error(loop, "配列、List、Dictionary の同期 foreach を指定してください");
        var cursor = "cueCursor" + loop.SpanStart;
        output.AppendLine($"{indent}for (auto {cursor} = m_cueObjects.get({Expression(loop.Expression)}).cursor(); {cursor}.has_next(); )");
        output.AppendLine(indent + "{");
        var itemType = CppType(model.GetDeclaredSymbol(loop).Type, loop);
        output.AppendLine($"{indent}    [[maybe_unused]] const {itemType} {name} = {cursor}.next();");
        Block(loop.Statement, indent + "    ");
        output.AppendLine(indent + "}");
        return true;
    }
}
