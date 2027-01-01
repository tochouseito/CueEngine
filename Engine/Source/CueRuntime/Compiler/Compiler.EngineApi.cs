using System;
using System.Linq;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace CueRuntime;

public sealed partial class Compiler
{
    // World の実装型や任意の型名を C++ に埋め込まず、値を受け取れる Component だけを許可する
    private static string ComponentType(ITypeSymbol type) => type?.ToDisplayString() switch
    {
        "Cue.TransformComponent" => "cue::math::floatTransform",
        "Cue.CameraComponent" => "cue::ScriptCamera",
        "Cue.SplineComponent" => "cue::ScriptSpline",
        "Cue.MeshRendererComponent" => "cue::ScriptMeshRenderer",
        _ => null
    };

    private string EngineType(ITypeSymbol type)
    {
        if (type is INamedTypeSymbol named && named.OriginalDefinition.ToDisplayString() == "Cue.ComponentResult<T>" &&
            ComponentType(named.TypeArguments[0]) is string component)
            return "std::optional<" + component + ">";
        return type?.ToDisplayString() switch
        {
            "Cue.GameObject" => "CueScriptEntity",
            "Cue.ObjectPool" => "CueScriptSceneRequest",
            "Cue.PoolInfo" => "CueScriptPoolInfo",
            "Cue.TimelineInfo" => "CueScriptTimelineInfo",
            "Cue.TimelineEvent" => "cue::ScriptTimelineEvent",
            "Cue.TimelineAction" => "cue::ScriptTimelineAction",
            "Cue.TimelineEventKind" => "cue::ScriptTimelineKind",
            "Cue.CameraRay" => "cue::ScriptCameraRay",
            "Cue.ScreenPoint" => "cue::ScriptScreenPoint",
            "Cue.SplineSample" => "cue::ScriptSplineSample",
            "Cue.SplineTravel" => "cue::ScriptSplineTravel",
            "Cue.UIColor" => "cue::UIColor",
            "Cue.UIStyle" => "cue::UIStyle",
            "Cue.ObjectList" => "std::vector<CueScriptEntity>",
            "Cue.RaycastHit" => "std::optional<cue::ScriptRayHit>",
            "Cue.AssetRequest" => "CueScriptAssetRequest",
            "Cue.SaveSlots" => "std::vector<std::uint32_t>",
            "Cue.SaveData" => "std::vector<std::byte>",
            "Cue.SaveOutcome" => "cue::script::SaveOutcome",
            "Cue.ItemRow" => "cue::ItemRow",
            "Cue.ItemNameRow" => "cue::ItemNameRow",
            "Cue.EnemyRow" => "cue::EnemyRow",
            _ => ComponentType(type)
        };
    }

    private string EngineMember(MemberAccessExpressionSyntax access)
    {
        var owner = model.GetTypeInfo(access.Expression).Type;
        var name = access.Name.Identifier.Text;
        if (owner is INamedTypeSymbol named && named.OriginalDefinition.ToDisplayString() == "Cue.ComponentResult<T>")
        {
            var value = Expression(access.Expression);
            return name switch
            {
                "Found" => value + ".has_value()",
                "Value" => "cue::script::checked_value(" + value + ")",
                _ => null
            };
        }
        if (owner?.ToDisplayString() == "Cue.RaycastHit")
        {
            var value = Expression(access.Expression);
            if (name == "HasHit") return value + ".has_value()";
            var field = name switch
            {
                "Object" => "entity", "Position" => "position", "Normal" => "normal", "Distance" => "distance",
                _ => throw Error(access, "未対応の物理 Hit メンバーです")
            };
            return "cue::script::checked_value(" + value + ")." + field;
        }
        if ((owner?.ToDisplayString() is "Cue.ObjectList" or "Cue.SaveSlots" && name == "Count") ||
            (owner?.ToDisplayString() == "Cue.SaveData" && name == "Length"))
            return "static_cast<std::int32_t>(" + Expression(access.Expression) + ".size())";
        var member = (owner?.ToDisplayString(), name) switch
        {
            ("Cue.SceneRef" or "Cue.AudioRef", "Id") => "id",
            ("Cue.PoolInfo", "Capacity") => "capacity",
            ("Cue.PoolInfo", "Available") => "available",
            ("Cue.PoolInfo", "InUse") => "inUse",
            ("Cue.PoolInfo", "Pending") => "pending",
            ("Cue.PoolInfo", "MaxCapacity") => "maxCapacity",
            ("Cue.TimelineInfo", "Position") => "position",
            ("Cue.TimelineInfo", "Length") => "length",
            ("Cue.TimelineInfo", "Speed") => "speed",
            ("Cue.TimelineInfo", "IsPlaying") => "isPlaying",
            ("Cue.TimelineInfo", "IsPaused") => "isPaused",
            ("Cue.TimelineInfo", "IsFinished") => "isFinished",
            ("Cue.TimelineInfo", "Loop") => "loop",
            ("Cue.TimelineInfo", "IsDistance") => "isDistance",
            ("Cue.TimelineInfo", "TriggerCount") => "triggerCount",
            ("Cue.TimelineInfo", "ActiveCount") => "activeCount",
            ("Cue.TimelineEvent", "TimelineId") => "timelineId",
            ("Cue.TimelineEvent", "EventId") => "eventId",
            ("Cue.TimelineEvent", "TrackId") => "trackId",
            ("Cue.TimelineEvent", "TargetId") => "targetId",
            ("Cue.TimelineEvent", "Name") => "name",
            ("Cue.TimelineEvent", "Position") => "position",
            ("Cue.TimelineEvent", "Action") => "action",
            ("Cue.TimelineEvent", "Kind") => "kind",
            ("Cue.SaveOutcome", "Published") => "isPublished",
            ("Cue.SaveOutcome", "DurabilityConfirmed") => "isDurabilityConfirmed",
            ("Cue.TransformComponent" or "Cue.SplineSample" or "Cue.SplineTravel", "Position") => "position",
            ("Cue.SplineSample" or "Cue.SplineTravel", "Tangent") => "tangent",
            ("Cue.SplineComponent" or "Cue.SplineTravel", "Length") => "length",
            ("Cue.SplineTravel", "StartDistance") => "startDistance",
            ("Cue.SplineTravel", "Distance") => "distance",
            ("Cue.SplineTravel", "Duration") => "duration",
            ("Cue.SplineTravel", "Loops") => "loops",
            ("Cue.SplineTravel", "MarkerCrossings") => "markerCrossings",
            ("Cue.SplineTravel", "IsFinished") => "isFinished",
            ("Cue.SplineTravel", "Loop") => "loop",
            ("Cue.SplineComponent", "IsClosed") => "isClosed",
            ("Cue.CameraRay" or "Cue.ScreenPoint", "IsValid") => "isValid",
            ("Cue.CameraRay", "Origin") => "origin",
            ("Cue.CameraRay", "Direction") => "direction",
            ("Cue.ScreenPoint", "Position") => "position",
            ("Cue.ScreenPoint", "Depth") => "depth",
            ("Cue.ScreenPoint", "IsInFrustum") => "isInFrustum",
            ("Cue.TransformComponent", "Scale") => "scale",
            ("Cue.CameraComponent", "VerticalFovRadians") => "verticalFovRadians",
            ("Cue.CameraComponent", "NearClip") => "nearClip",
            ("Cue.CameraComponent", "FarClip") => "farClip",
            ("Cue.MeshRendererComponent", "AssetId") => "assetId",
            ("Cue.ItemRow" or "Cue.EnemyRow", "NameKey") => "nameKey",
            ("Cue.ItemRow" or "Cue.EnemyRow", "Attack") => "attack",
            ("Cue.ItemRow", "Price") => "price",
            ("Cue.EnemyRow", "Hp") => "hp",
            ("Cue.EnemyRow", "AttackIntervalMs") => "attackIntervalMs",
            ("Cue.ItemNameRow", "Ja") => "ja",
            ("Cue.ItemNameRow", "En") => "en.value_or(std::string{})",
            _ => null
        };
        return member == null ? null : Expression(access.Expression) + "." + member;
    }

    private string EngineCall(InvocationExpressionSyntax call, IMethodSymbol method, Func<ExpressionSyntax, string> emit)
    {
        var args = call.ArgumentList.Arguments;
        string Arg(int index) => emit(args[index].Expression);
        string Args() => Arguments(call.ArgumentList, emit);
        string Require(string value) => "cue::script::require(" + value + ")";
        string Target(int index = 0) => Require("game_object().resolve(" + Arg(index) + ")");
        string Timeline(string operation, string parameters = "") =>
            (method.ReturnsVoid ? "(void)" : "") +
            Require("game_object().timeline(" + Arg(0) + ", CUE_TIMELINE_" + operation + parameters + ")");
        string Component()
        {
            var type = method.TypeArguments[0];
            if (type.ToDisplayString() == "Cue.SplineComponent" && method.Name is "AddComponent" or "RemoveComponent")
                throw Error(call, "SplineComponent は読み取り専用です");
            return ComponentType(type) ?? throw Error(call, "取得できない Component 型です");
        }
        string Find()
        {
            var function = method.Name == "FindByName" ? "find_by_name" : "find_by_id";
            var key = Arg(args.Count - 1) + (method.Name == "Resolve" ? ".id" : "");
            var scene = args.Count == 1 ? "" : Require("game_object().loaded_scene(" + Arg(0) + ")") + ", ";
            return "cue::script::found_entity(game_object()." + function + "(" + scene + key + "))";
        }

        if (method?.ContainingType?.SpecialType == SpecialType.System_Int32 && method.Name == "ToString" &&
            args.Count == 0 && call.Expression is MemberAccessExpressionSyntax number)
            return "std::to_string(" + emit(number.Expression) + ")";
        if (method?.ContainingType?.ToDisplayString() == "System.Math" &&
            method.ReturnType.SpecialType == SpecialType.System_Int32 && method.Name is "Min" or "Max" or "Clamp")
        {
            if (args.Any(arg => arg.NameColon != null)) throw Error(call, "位置引数を指定してください");
            return method.Name == "Clamp" ? "cue::script::clamp_to_int(" + Args() + ")" :
                "(std::" + method.Name.ToLowerInvariant() + "<std::int32_t>)(" + Args() + ")";
        }
        if (method?.ContainingType?.ToDisplayString() != "Cue.Behaviour") return null;
        var code = method.Name switch
        {
            "SceneById" => "cue::ScriptSceneRef{" + Arg(0) + "}",
            "ClampToInt" => "cue::script::clamp_to_int(" + Args() + ")",
            "UiLine" => "cue::script::ui_line(" + Args() + ")",
            "RequireObject" => "(void)" + Require("find_object(" + Arg(0) + ").try_object()"),
            "Self" => "game_object().handle()",
            "Resolve" or "FindByName" or "FindById" => Find(),
            "IsAlive" => "game_object().resolve(" + Arg(0) + ").has_value()",
            "PreparePool" => Require("game_object().prepare_pool(" + Arg(0) + ".id, " +
                Arg(1) + ", " + Arg(2) + ", " + Arg(3) + ")"),
            "PoolStatus" => Require("game_object().scene_load_status(" + Arg(0) + ")"),
            "GetPoolInfo" => Require("game_object().pool_info(" + Arg(0) + ")"),
            "TryAcquire" => Require("game_object().acquire_pool(" + Arg(0) + ")"),
            "ReturnToPool" => Require("game_object().return_to_pool(" + Arg(0) + ")"),
            "DisposePool" => Require("game_object().cancel_scene_load(" + Arg(0) + ")"),
            "GetTimelineInfo" => Timeline("INFO"),
            "PlayTimeline" => Timeline("PLAY", args.Count == 1 ? ", 1.0" : ", " + Arg(2) + ", " + Arg(1)),
            "PauseTimeline" => Timeline("PAUSE"),
            "ResumeTimeline" => Timeline("RESUME"),
            "StopTimeline" => Timeline("STOP"),
            "SeekTimeline" => Timeline("SEEK", ", " + Arg(1)),
            "SetTimelineSpeed" => Timeline("SPEED", ", " + Arg(1)),
            "AdvanceTimelineDistance" => Timeline("DISTANCE", ", " + Arg(1)),
            "SameObject" => "cue::script::same_object(" + Args() + ")",
            "IsActive" => Require(Target() + ".is_active()"),
            "SetActive" => Require(Target() + ".set_active(" + Arg(1) + ")"),
            "CreateObject" => Require("game_object().create_object(" + Args() + ")"),
            "Destroy" => Require(Target() + ".destroy()"),
            "GetParent" => Require(Target() + ".parent()"),
            "SetParent" => Require(Target() + ".set_parent(" + Target(1) + ".handle())"),
            "ClearParent" => Require(Target() + ".set_parent()"),
            "WorldPosition" => Require(Target() + ".world_transform()") + ".position",
            "SampleSpline" => Require(Target() + ".sample_spline(" + Arg(1) + ")"),
            "TravelSpline" => Require(Target() + ".travel_spline(" + Arg(1) + ", " + Arg(2) +
                (args.Count == 4 ? ", " + Arg(3) : "") + ")"),
            "SetPosition" or "SetScale" => "cue::script::set_local_vector(" + Target() + ", " + Arg(1) +
                (method.Name == "SetScale" ? ", true)" : ", false)"),
            "GetComponent" => Require(Target() + ".get_component<" + Component() + ">()"),
            "TryGetComponent" => "cue::script::try_component<" + Component() + ">(game_object(), " + Arg(0) + ")",
            "AddComponent" or "RemoveComponent" => Require(Target() + ".change_component<" + Component() + ">(" +
                (method.Name == "AddComponent" ? "true" : "false") + ")"),
            "GetMainCamera" => Require("game_object().main_camera()"),
            "ScreenPointToRay" => Require("game_object().screen_point_to_ray(" + Arg(0) + ")"),
            "WorldToScreenPoint" => Require("game_object().world_to_screen_point(" + Arg(0) + ")"),
            "SetMainCamera" when args.Count == 0 ||
                method.Parameters[0].Type.SpecialType == SpecialType.System_Double =>
                Require("game_object().set_main_camera(" + Args() + ")"),
            "SetMainCamera" => Require((method.Parameters[0].Type.SpecialType == SpecialType.System_String
                ? Require("find_by_name(" + Arg(0) + ")") : Target()) +
                ".set_main_camera(" + (args.Count == 2 ? Arg(1) : "") + ")"),
            "TrySetMainCamera" => "try_set_main_camera(" + Args() + ")",
            "ClearMainCamera" => "clear_main_camera()",
            "PlayCameraShake" => Require("game_object().play_camera_shake(" + Args() + ")"),
            "StopCameraShake" => Require("game_object().stop_camera_shake(" + Arg(0) + ")"),
            "StopAllCameraShakes" => Require("game_object().stop_camera_shake()"),
            "SetCamera" => Require(Target() + ".set_camera({" + Arg(1) + ", " + Arg(2) + ", " + Arg(3) + "})"),
            "SetBaseColor" => "cue::script::set_color(" + Target() + ", " + Arg(1) + ", " + Arg(2) + ")",
            "ClearBaseColor" => Require(Target() + ".set_base_color(std::nullopt)"),
            "SetMaterialFloat" => Require(Target() + ".set_material_float(" + Arg(1) + ", " + Arg(2) + ", " + Arg(3) + ")"),
            "SetMaterialColor" or "SetMaterialVector" when args.Count == 5 =>
                "cue::script::set_material_xyzw(" + Target() + ", " + Arg(1) + ", " + Arg(2) + ", " + Arg(3) + ", " + Arg(4) + ")",
            "SetMaterialColor" or "SetMaterialVector" =>
                Require(Target() + ".set_material_vector(" + Arg(1) + ", " + Arg(2) + ", " + Arg(3) + ")"),
            "ClearMaterialParameter" => Require(Target() + ".clear_material_parameter(" + Arg(1) + ", " + Arg(2) + ")"),
            "AddForce" => "add_force(" + Args() + ")",
            "AddImpulse" => "add_impulse(" + Args() + ")",
            "Raycast" => "raycast(" + Args() + ")",
            "SphereCast" => "sphere_cast(" + Args() + ")",
            "CapsuleCast" => "capsule_cast(" + Args() + ")",
            "OverlapBox" => "overlap_box(" + Args() + ")",
            "ObjectAt" => "cue::script::object_at(" + Args() + ")",
            "PlayAnimation" => "cue::script::play_clip(game_object(), " + Args() + ")",
            "SetAnimationPlaying" => "set_animation_playing(" + Args() + ")",
            "SeekAnimation" => "seek_animation(" + Args() + ")",
            "SeekEffect" => "seek_effect(" + Args() + ")",
            "SetEffectSpeed" => "set_effect_speed(" + Args() + ")",
            "SetEffectSeed" => "set_effect_seed(" + Args() + ")",
            "SetEffectParameter" => "set_effect_parameter(" + Args() + ")",
            "ClearEffectParameter" => "clear_effect_parameter(" + Args() + ")",
            "RequestAsset" or "PrefetchAsset" => "cue::script::request(game_object(), " + Arg(0) +
                (method.Name == "PrefetchAsset" ? ", true)" : ", false)"),
            "AssetStatus" => Require("game_object().asset_status(" + Args() + ")"),
            "CancelAsset" => Require("game_object().cancel_asset(" + Args() + ")"),
            "ReleaseAsset" => Require("game_object().release_asset(" + Args() + ")"),
            "SetMaterial" => Require(Target() + ".set_material(" + Arg(1) + ")"),
            "ClearMaterial" => Require(Target() + ".set_material({})"),
            "GetRow" => "open_table(" + Arg(0) + ").get(" + Arg(1) + ")",
            "HasRow" => "open_table(" + Arg(0) + ").find(" + Arg(1) + ").has_value()",
            "HasSave" => "load_slot(" + Args() + ").has_value()",
            "ListSaveSlots" => "list_save_slots()",
            "SlotAt" => "cue::script::slot_at(" + Args() + ")",
            "EmptySave" => "std::vector<std::byte>{}",
            "AppendInt" => "cue::script::append_number<std::int32_t>(" + Args() + ")",
            "AppendFloat" => "cue::script::append_number<float>(" + Args() + ")",
            "AppendByte" => "cue::script::append_byte(" + Args() + ")",
            "ReadInt" => "cue::script::read_number<std::int32_t>(" + Args() + ")",
            "ReadFloat" => "cue::script::read_number<float>(" + Args() + ")",
            "ReadByte" => "cue::script::read_byte(" + Args() + ")",
            "SaveBytes" => "cue::script::save_bytes(game_object(), " + Args() + ").isPublished",
            "SaveBytesWithResult" => "cue::script::save_bytes(game_object(), " + Args() + ")",
            "LoadBytes" => "load_slot(" + Args() + ").value_or(std::vector<std::byte>{})",
            "SaveText" => "cue::script::save_text(game_object(), " + Args() + ").isPublished",
            "SaveTextWithResult" => "cue::script::save_text(game_object(), " + Args() + ")",
            "LoadText" => "cue::script::load_text(game_object(), " + Args() + ")",
            "RemoveSave" => "remove_slot(" + Args() + ")",
            "DisplayWidth" => "display_settings().width",
            "DisplayHeight" => "display_settings().height",
            "MaxFps" => "display_settings().maxFps",
            "VSync" => "display_settings().isVSyncEnabled",
            "SetDisplay" => "cue::script::set_display(game_object(), " + Args() + ")",
            "UpdateTick" => "update_tick()",
            "DeltaNanoseconds" => "delta_time().count()",
            _ => null
        };
        if (code == null) return null;
        if (args.Any(arg => arg.NameColon != null || arg.RefKindKeyword.Kind() != SyntaxKind.None))
            throw Error(call, "位置引数を指定してください");
        return call.Parent is ExpressionStatementSyntax && !method.ReturnsVoid ? "(void)" + code : code;
    }
}
