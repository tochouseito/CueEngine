using System.Linq;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace CueRuntime;

public sealed partial class Compiler
{
    // 補助関数では基本型を値渡しにする。衝突情報だけは現在のコールバックから借用する
    private string MethodParameter(IParameterSymbol p, SyntaxNode at)
    {
        if (p.RefKind != RefKind.None || p.IsParams || p.IsOptional || p.GetAttributes().Length != 0)
            throw Error(at, "ref、out、params、省略可能な引数には対応していません");
        var type = p.Type.ToDisplayString() == "Cue.Collision" ? "const cue::ScriptCollision &" : CppType(p.Type, at);
        return type + " a_" + Identifier(((ParameterSyntax)p.DeclaringSyntaxReferences[0].GetSyntax()).Identifier);
    }

    private string Signature(MethodDeclarationSyntax method, IMethodSymbol symbol)
    {
        var result = symbol.ReturnsVoid ? "void" : CppType(symbol.ReturnType, method);
        var parameters = symbol.Parameters.Select(p => MethodParameter(p, method));
        return $"{result} helper_{Identifier(method.Identifier)}({string.Join(", ", parameters)})";
    }

    private void HelperMethod(MethodDeclarationSyntax method, IMethodSymbol symbol)
    {
        if (symbol.DeclaredAccessibility is not (Accessibility.Private or Accessibility.Public) ||
            symbol.IsStatic || symbol.IsGenericMethod || symbol.ReturnsByRef || symbol.ReturnsByRefReadonly ||
            symbol.IsAsync || method.AttributeLists.Count != 0 || method.Body == null && method.ExpressionBody == null)
            throw Error(method, "同期のインスタンス関数を指定してください");
        var isPublic = symbol.DeclaredAccessibility == Accessibility.Public;
        var readsInput = method.DescendantNodes().OfType<InvocationExpressionSyntax>().Any(call =>
            model.GetSymbolInfo(call).Symbol?.ContainingType?.ToDisplayString() == "Cue.Input");
        Line(method);
        output.AppendLine("    " + Signature(method, symbol) + (isPublic ? " override" : ""));
        if (method.Body != null)
        {
            Block(method.Body, "    ", readsInput, isPublic && usesManagedHeap);
        }
        else
        {
            if (readsInput) throw Error(method, "入力を読む関数ではブロックを使用してください");
            output.AppendLine("    {");
            BeginCall(method.ExpressionBody.Expression, Identifier(method.Identifier));
            if (isPublic && usesManagedHeap) StateScope(false);
            output.AppendLine("        " + (symbol.ReturnsVoid ? "" : "return ") +
                              Expression(method.ExpressionBody.Expression) + ";");
            EndCall();
            output.AppendLine("    }");
        }
    }

    private string Increment(ExpressionSyntax expr, ExpressionSyntax operand, string op)
    {
        if (operand is not IdentifierNameSyntax || !IsInteger(model.GetTypeInfo(operand).Type))
            throw Error(expr, "整数変数のインクリメント・デクリメントに対応しています");
        var dest = Expression(operand);
        var value = IntegerOperation(model.GetTypeInfo(operand).Type, op[..1], dest, "1", expr);
        return $"{dest} = {value}";
    }

    private string Iterator(ExpressionSyntax expr)
    {
        switch (expr)
        {
        case PostfixUnaryExpressionSyntax p when p.OperatorToken.Text is "++" or "--":
            return Increment(expr, p.Operand, p.OperatorToken.Text);
        case PrefixUnaryExpressionSyntax p when p.OperatorToken.Text is "++" or "--":
            return Increment(expr, p.Operand, p.OperatorToken.Text);
        case AssignmentExpressionSyntax a when a.Left is IdentifierNameSyntax &&
            a.OperatorToken.Text is "=" or "+=" or "-=" or "*=" or "/=":
            var dest = Expression(a.Left);
            var value = Expression(a.Right);
            var type = model.GetTypeInfo(a.Left).Type;
            if (IsInteger(type) && a.OperatorToken.Text != "=")
                return dest + " = " + IntegerOperation(type, a.OperatorToken.Text[..1], dest, value, a);
            return dest + " " + a.OperatorToken.Text + " " + value;
        default:
            throw Error(expr, "for の更新式には変数への代入または ++、-- を指定してください");
        }
    }

    // continue 時の更新、break の到達先、ブロックの生存期間をそれぞれ同形の構文で維持する
    private bool FlowStatement(StatementSyntax statement, string indent)
    {
        switch (statement)
        {
        case BlockSyntax block:
            Block(block, indent);
            break;
        case ExpressionStatementSyntax e when e.Expression.IsKind(SyntaxKind.PostIncrementExpression) ||
            e.Expression.IsKind(SyntaxKind.PostDecrementExpression) || e.Expression.IsKind(SyntaxKind.PreIncrementExpression) ||
            e.Expression.IsKind(SyntaxKind.PreDecrementExpression):
            output.AppendLine(indent + Iterator(e.Expression) + ";");
            break;
        case WhileStatementSyntax loop:
            output.AppendLine(indent + "while (" + Expression(loop.Condition) + ")");
            Block(loop.Statement, indent);
            break;
        case ForStatementSyntax loop:
            var init = string.Join(", ", loop.Initializers.Select(Iterator));
            if (loop.Declaration != null)
            {
                if (loop.Declaration.Variables.Count != 1 || loop.Declaration.Variables[0].Initializer == null)
                    throw Error(loop.Declaration, "for の初期化では変数を一つ初期化してください");
                var v = loop.Declaration.Variables[0];
                init = CppType(((ILocalSymbol)model.GetDeclaredSymbol(v)).Type, v) + " local_" +
                    Identifier(v.Identifier) + " = " + Expression(v.Initializer.Value);
            }
            var condition = loop.Condition == null ? "true" : Expression(loop.Condition);
            var update = string.Join(", ", loop.Incrementors.Select(Iterator));
            output.AppendLine($"{indent}for ({init}; {condition}; {update})");
            Block(loop.Statement, indent);
            break;
        case BreakStatementSyntax:
            output.AppendLine(indent + "break;");
            break;
        case ContinueStatementSyntax:
            output.AppendLine(indent + "continue;");
            break;
        case SwitchStatementSyntax branch:
            var type = model.GetTypeInfo(branch.Expression).Type;
            if (!IsInteger(type) && type.TypeKind != TypeKind.Enum)
                throw Error(branch.Expression, "switch は整数または列挙型を指定してください");
            output.AppendLine(indent + "switch (" + Expression(branch.Expression) + ")");
            output.AppendLine(indent + "{");
            foreach (var section in branch.Sections)
            {
                foreach (var label in section.Labels)
                {
                    output.AppendLine(indent + (label switch
                    {
                        DefaultSwitchLabelSyntax => "default:",
                        CaseSwitchLabelSyntax c => "case " + Expression(c.Value) + ":",
                        _ => throw Error(label, "パターン付きの case は未対応です")
                    }));
                }
                output.AppendLine(indent + "{");
                foreach (var child in section.Statements) Statement(child, indent + "    ");
                output.AppendLine(indent + "}");
            }
            output.AppendLine(indent + "}");
            break;
        default:
            return false;
        }
        return true;
    }
}
