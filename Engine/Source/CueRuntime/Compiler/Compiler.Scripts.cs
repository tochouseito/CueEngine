using System;
using System.Collections.Generic;
using System.Linq;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace CueRuntime;

public sealed partial class Compiler
{
    private static bool IsBehaviour(ITypeSymbol type) => type?.BaseType?.ToDisplayString() == "Cue.Behaviour";

    // 公開メソッドとイベントだけを型契約にする。別の cpp の実体を include しない
    private static string InterfaceName(ITypeSymbol type) => "CueScriptContract_" +
        Identifier(((ClassDeclarationSyntax)type.DeclaringSyntaxReferences[0].GetSyntax()).Identifier);

    private string Interfaces(ClassDeclarationSyntax script, INamedTypeSymbol symbol)
    {
        var targets = new List<INamedTypeSymbol>();
        if (nativeBase == null) targets.Add(symbol);
        foreach (var call in script.DescendantNodes().OfType<InvocationExpressionSyntax>())
        {
            if (model.GetSymbolInfo(call).Symbol is not IMethodSymbol method ||
                method.ContainingType.ToDisplayString() != "Cue.Behaviour" || method.Name != "GetScript") continue;
            var type = method.TypeArguments.Single() as INamedTypeSymbol;
            if (!IsBehaviour(type) || type.GetAttributes().Any(a => a.AttributeClass.Name == "NativeBaseAttribute"))
                throw Error(call, "GetScript は登録済みの CueRuntime Behaviour を指定してください");
            if (!targets.Any(t => SymbolEqualityComparer.Default.Equals(t, type))) targets.Add(type);
        }
        foreach (var type in targets)
        {
            var name = InterfaceName(type);
            output.AppendLine($"class {name} : public cue::Behaviour\n{{\n  public:");
            foreach (var member in type.GetMembers())
            {
                if (member is IMethodSymbol { MethodKind: MethodKind.Ordinary, DeclaredAccessibility: Accessibility.Public } method)
                {
                    var syntax = (MethodDeclarationSyntax)method.DeclaringSyntaxReferences.Single().GetSyntax();
                    output.AppendLine("    virtual " + Signature(syntax, method) + " = 0;");
                }
                if (member is IEventSymbol ev)
                {
                    if (ev.Type is not INamedTypeSymbol action || action.Name != "Action" ||
                        action.ContainingNamespace.ToDisplayString() != "System" || action.TypeArguments.Length != 1 ||
                        ev.IsStatic || ev.DeclaredAccessibility != Accessibility.Public)
                        throw Error(ev.DeclaringSyntaxReferences[0].GetSyntax(), "public event Action<T> を指定してください");
                    var eventSyntax = (VariableDeclaratorSyntax)ev.DeclaringSyntaxReferences[0].GetSyntax();
                    if (eventSyntax.Initializer != null)
                        throw Error(eventSyntax, "イベントの初期化は購読時に行います");
                    output.AppendLine($"    cue::ScriptEvent<{CppType(action.TypeArguments[0], eventSyntax)}> signal_{Identifier(eventSyntax.Identifier)};");
                }
            }
            output.AppendLine("};");
        }
        return nativeBase ?? InterfaceName(symbol);
    }

    private bool EventStatement(ExpressionSyntax expression, string indent)
    {
        if (expression is AssignmentExpressionSyntax change &&
            model.GetSymbolInfo(change.Left).Symbol is IEventSymbol ev)
        {
            if (change.Right is not IdentifierNameSyntax handler ||
                model.GetSymbolInfo(handler).Symbol is not IMethodSymbol receiver || receiver.IsStatic ||
                !receiver.ReturnsVoid || receiver.Parameters.Length != 1 ||
                change.OperatorToken.Text is not ("+=" or "-="))
                throw Error(change, "購読には同じ Behaviour の void メソッドを指定してください");
            var id = Identifier(handler.Identifier);
            var action = change.OperatorToken.Text == "+=" ?
                $"connect(*this, \"{id}\", [this](const auto &a_value) {{ helper_{id}(a_value); }})" :
                $"disconnect(*this, \"{id}\")";
            var invoke = $"signal_{ev.Name}.{action};";
            if (change.Left is MemberAccessExpressionSyntax access && access.Expression is not ThisExpressionSyntax)
                invoke = $"{Expression(access.Expression)}.invoke([&](auto &a_target) {{ a_target.{invoke} }});";
            output.AppendLine(indent + invoke);
            return true;
        }
        var (target, args) = expression switch
        {
            ConditionalAccessExpressionSyntax c when c.WhenNotNull is InvocationExpressionSyntax call &&
                call.Expression is MemberBindingExpressionSyntax b && b.Name.Identifier.Text == "Invoke"
                => (c.Expression, call.ArgumentList),
            InvocationExpressionSyntax call when call.Expression is MemberAccessExpressionSyntax a &&
                a.Name.Identifier.Text == "Invoke" => (a.Expression, call.ArgumentList),
            InvocationExpressionSyntax call => (call.Expression, call.ArgumentList),
            _ => (null, null)
        };
        if (target == null || model.GetSymbolInfo(target).Symbol is not IEventSymbol signal) return false;
        output.AppendLine($"{indent}signal_{signal.Name}.publish({Arguments(args)});");
        return true;
    }

    private string ScriptCall(InvocationExpressionSyntax call, IMethodSymbol method, Func<ExpressionSyntax, string> emit)
    {
        if (method.Name == "GetScript" && method.ContainingType.ToDisplayString() == "Cue.Behaviour")
        {
            var args = call.ArgumentList.Arguments;
            if (args.Any(a => a.NameColon != null)) throw Error(call, "位置引数を指定してください");
            var target = emit(args[0].Expression);
            if (method.Parameters[0].Type.ToDisplayString() == "Cue.ObjectRef")
                target = $"cue::script::found_entity(game_object().find_by_id({target}.id))";
            var instance = args.Count == 1 ? "\"\"" : emit(args[1].Expression);
            return CppType(method.ReturnType, call) + "{" + target + ", " + instance + "}";
        }
        if (!IsBehaviour(method.ContainingType)) return null;
        var expression = "helper_" + method.Name + "(" + Arguments(call.ArgumentList, emit) + ")";
        if (call.Expression is not MemberAccessExpressionSyntax access || access.Expression is ThisExpressionSyntax)
            return expression;
        if (method.DeclaredAccessibility != Accessibility.Public)
            throw Error(call, "別のインスタンスでは public メソッドを指定してください");
        return emit(access.Expression) + ".invoke([&](auto &a_target) { return a_target." + expression + "; })";
    }
}
