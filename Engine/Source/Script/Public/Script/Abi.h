#pragma once

#include <stdint.h>

#if defined(_MSC_VER)
#define CUE_SCRIPT_CALL __cdecl
#define CUE_SCRIPT_EXPORT __declspec(dllexport)
#else
#define CUE_SCRIPT_CALL
#define CUE_SCRIPT_EXPORT __attribute__((visibility("default")))
#endif

#define CUE_SCRIPT_ABI_VERSION 41u
#define CUE_SCRIPT_ABI_VERSION_40 40u
#define CUE_SCRIPT_ABI_VERSION_39 39u
#define CUE_SCRIPT_ABI_VERSION_38 38u
#define CUE_SCRIPT_ABI_VERSION_37 37u
#define CUE_SCRIPT_ABI_VERSION_36 36u
#define CUE_SCRIPT_ABI_VERSION_35 35u
#define CUE_SCRIPT_ABI_VERSION_34 34u
#define CUE_SCRIPT_ABI_VERSION_33 33u
#define CUE_SCRIPT_ABI_VERSION_32 32u
#define CUE_SCRIPT_ABI_VERSION_31 31u
#define CUE_SCRIPT_ABI_VERSION_30 30u
#define CUE_SCRIPT_ABI_VERSION_29 29u
#define CUE_SCRIPT_ABI_VERSION_28 28u
#define CUE_SCRIPT_ABI_VERSION_27 27u
#define CUE_SCRIPT_ABI_VERSION_26 26u
#define CUE_SCRIPT_ABI_VERSION_25 25u
#define CUE_SCRIPT_ABI_VERSION_24 24u
#define CUE_SCRIPT_ABI_VERSION_23 23u
#define CUE_SCRIPT_ABI_VERSION_22 22u
#define CUE_SCRIPT_ABI_VERSION_21 21u
#define CUE_SCRIPT_ABI_VERSION_20 20u
#define CUE_SCRIPT_ABI_VERSION_19 19u
#define CUE_SCRIPT_ABI_VERSION_18 18u
#define CUE_SCRIPT_ABI_VERSION_17 17u
#define CUE_SCRIPT_ABI_VERSION_16 16u
#define CUE_SCRIPT_ABI_VERSION_15 15u
#define CUE_SCRIPT_ABI_VERSION_14 14u
#define CUE_SCRIPT_ABI_VERSION_13 13u
#define CUE_SCRIPT_ABI_VERSION_12 12u
#define CUE_SCRIPT_ABI_VERSION_11 11u
#define CUE_SCRIPT_ABI_VERSION_10 10u
#define CUE_SCRIPT_ABI_VERSION_9 9u
#define CUE_SCRIPT_ABI_VERSION_8 8u
#define CUE_SCRIPT_ABI_VERSION_7 7u
#define CUE_SCRIPT_ABI_VERSION_6 6u
#define CUE_SCRIPT_ABI_VERSION_5 5u
#define CUE_SCRIPT_ABI_VERSION_4 4u
#define CUE_SCRIPT_ABI_VERSION_3 3u
#define CUE_SCRIPT_ABI_VERSION_2 2u
#define CUE_SCRIPT_MESH_ID_CAPACITY 256u
#define CUE_SCRIPT_INPUT_KEY_CAPACITY 128u
#define CUE_SCRIPT_INPUT_BUTTON_CAPACITY 5u

#ifdef __cplusplus
extern "C"
{
#endif

    // ABI は固定幅の値と呼出中だけ有効な借用を渡す。所有値は生成した Module で回収する
    typedef struct CueScriptString
    {
        const char *data;
        uint32_t size;
    } CueScriptString;

    // 時刻とパラメーター値は double で渡し、32 bit の Seed も丸めずに受け渡す
    enum
    {
        CUE_SCRIPT_EFFECT_PLAY = 0,
        CUE_SCRIPT_EFFECT_PAUSE = 1,
        CUE_SCRIPT_EFFECT_RESUME = 2,
        CUE_SCRIPT_EFFECT_STOP = 3,
        CUE_SCRIPT_EFFECT_SEEK = 4,
        CUE_SCRIPT_EFFECT_SPEED = 5,
        CUE_SCRIPT_EFFECT_SEED = 6,
        CUE_SCRIPT_EFFECT_SET = 7,
        CUE_SCRIPT_EFFECT_CLEAR = 8,
        CUE_SCRIPT_EFFECT_REPLACE = 9,
        CUE_SCRIPT_EFFECT_CANCEL = 10
    };

    enum
    {
        CUE_SCRIPT_UI_LABEL = 0,
        CUE_SCRIPT_UI_BUTTON = 1,
        CUE_SCRIPT_UI_BAR = 2
    };

    enum
    {
        CUE_SCRIPT_AUDIO_MASTER = 0,
        CUE_SCRIPT_AUDIO_BGM = 1,
        CUE_SCRIPT_AUDIO_SFX = 2
    };

    // 画面左上が原点の正規化矩形と呼出中だけ借用する文字列
    typedef struct CueScriptUiWidget
    {
        uint32_t kind;
        float x;
        float y;
        float width;
        float height;
        float fraction;
        CueScriptString text;
    } CueScriptUiWidget;

    // ABI 30。従来の Widget のサイズを維持し、装飾とスタイルは専用の入口で複写する
    typedef struct CueScriptUiColor
    {
        float r, g, b, a;
    } CueScriptUiColor;

    typedef struct CueScriptUiStyle
    {
        CueScriptUiColor background, text, border, fill;
        float borderWidth, radius, padding, opacity;
    } CueScriptUiStyle;

    enum
    {
        CUE_SCRIPT_UI_RECT = 0,
        CUE_SCRIPT_UI_OUTLINE = 1,
        CUE_SCRIPT_UI_LINE = 2
    };
    typedef struct CueScriptUiShape
    {
        uint32_t kind;
        float geometry[4];
        CueScriptUiColor color;
        float thickness;
        uint32_t layer;
    } CueScriptUiShape;

    // ABI 31。頂点列と Texture ID の借用は同期呼出内に限る
    enum { CUE_SCRIPT_UI_MAX_POLYGON_POINTS = 64 };
    typedef struct CueScriptUiPoint
    {
        float x, y;
    } CueScriptUiPoint;

    typedef struct CueScriptUiImage
    {
        CueScriptString texture;
        float rect[4];
        CueScriptUiColor color;
        float rotationDegrees;
        CueScriptUiPoint pivot;
        float slices[4];
        uint32_t layer;
    } CueScriptUiImage;

    // ABI 28 以降の数値 set_property 専用。Setter を呼ばず、Instance を変えずに拒否した場合だけ返す
    enum
    {
        CUE_SCRIPT_PROPERTY_RANGE_REJECTED = 4
    };

    // code は 0=成功、1=入力、2=Platform、3=Fatal、4=数値範囲の事前拒否。文字列は必ず終端する
    typedef struct CueScriptStatus
    {
        uint32_t code;
        char message[384];
    } CueScriptStatus;

    enum
    {
        CUE_SCRIPT_COMPONENT_TRANSFORM = 1,
        CUE_SCRIPT_COMPONENT_CAMERA = 2,
        CUE_SCRIPT_COMPONENT_MESH_RENDERER = 3
    };

    typedef struct CueScriptEntity
    {
        uint64_t world;
        uint32_t index;
        uint64_t generation;
    } CueScriptEntity;

    enum
    {
        CUE_SCRIPT_COLLISION_ENTER = 0,
        CUE_SCRIPT_COLLISION_STAY = 1,
        CUE_SCRIPT_COLLISION_EXIT = 2
    };

    // ABI 15 の物理通知。Exit の other は World ですでに失効している場合がある
    typedef struct CueScriptCollisionEvent
    {
        CueScriptEntity other;
        uint32_t phase;
        uint32_t isTrigger;
    } CueScriptCollisionEvent;

    // ABI 18 の Raycast 結果。entity.world が 0 ならヒットなし
    typedef struct CueScriptRayHit
    {
        CueScriptEntity entity;
        float position[3];
        float normal[3];
        float distance;
    } CueScriptRayHit;

    // Cast の種類は Ray=0、Sphere=1、Y 軸 Capsule=2
    typedef struct CueScriptPhysicsCast
    {
        float origin[3];
        float direction[3];
        float distance;
        float radius;
        float halfHeight;
        uint32_t kind;
        uint32_t includesTriggers;
        uint32_t layers;
    } CueScriptPhysicsCast;

    // セーブデータのコピーに失敗した受取側は 0 を返す
    typedef uint32_t(CUE_SCRIPT_CALL *CueScriptSlotsCallback)(void *, const uint32_t *, uint64_t);
    typedef uint32_t(CUE_SCRIPT_CALL *CueScriptBytesCallback)(void *, const void *, uint64_t);

    // Entity 配列は Callback 中だけ借用する。コピー失敗では 0 を返す
    typedef uint32_t(CUE_SCRIPT_CALL *CueScriptOverlapCallback)(void *, const CueScriptEntity *, uint32_t);

    typedef struct CueScriptSceneInstance
    {
        uint64_t world;
        uint32_t index;
        uint64_t generation;
    } CueScriptSceneInstance;

    // Asset の CPU 読込を一つの Scene Instance が参照する。保存や別 World への持ち越しには使わない
    typedef struct CueScriptAssetRequest
    {
        uint64_t world;
        uint64_t value;
    } CueScriptAssetRequest;

    // Scene / Prefab 一件の要求。完了後の Instance と区別し、別 World には持ち越さない
    typedef struct CueScriptSceneRequest
    {
        uint64_t world;
        uint64_t value;
    } CueScriptSceneRequest;

    // ABI 39。Scene が所有するプールの統計を値で受け取る
    typedef struct CueScriptPoolInfo
    {
        int32_t capacity;
        int32_t available;
        int32_t inUse;
        int32_t pending;
        int32_t maxCapacity;
    } CueScriptPoolInfo;

    // ABI 40。再生位置は秒または World 距離。時刻と距離を混在させない
    enum
    {
        CUE_TIMELINE_INFO,
        CUE_TIMELINE_PLAY,
        CUE_TIMELINE_PAUSE,
        CUE_TIMELINE_RESUME,
        CUE_TIMELINE_STOP,
        CUE_TIMELINE_SEEK,
        CUE_TIMELINE_SPEED,
        CUE_TIMELINE_DISTANCE
    };

    typedef struct CueScriptTimelineInfo
    {
        double position;
        double length;
        double speed;
        uint32_t isPlaying;
        uint32_t isPaused;
        uint32_t isFinished;
        uint32_t loop;
        uint32_t isDistance;
        int32_t triggerCount;
        int32_t activeCount;
    } CueScriptTimelineInfo;

    // ABI 41。文字列は通知中だけ借用する。位置は Timeline と同じ秒または World 距離
    typedef struct CueScriptTimelineEvent
    {
        CueScriptString timelineId;
        CueScriptString eventId;
        CueScriptString trackId;
        CueScriptString targetId;
        CueScriptString name;
        double position;
        int32_t action;
        int32_t kind;
    } CueScriptTimelineEvent;

    // Key / Button は GameInput の値順。各 Byte は down=1, pressed=2, released=4 の組合せ
    typedef struct CueScriptInput
    {
        uint8_t keys[CUE_SCRIPT_INPUT_KEY_CAPACITY];
        uint8_t buttons[CUE_SCRIPT_INPUT_BUTTON_CAPACITY];
        int32_t mouseDeltaX;
        int32_t mouseDeltaY;
        int32_t wheelX;
        int32_t wheelY;
        uint32_t isCaptured;
    } CueScriptInput;

    // UI 消費後の有効な位置のみを渡す。旧 DLL が確保する CueScriptInput の長さは変えない
    typedef struct CueScriptPointer
    {
        float x, y;
        float pressX, pressY;
        uint32_t hasPointer, hasPress, didReset;
    } CueScriptPointer;

    // 入力の既存 ABI を保ったまま、Controller の状態だけを v18 の末尾から取得する
    enum
    {
        CUE_SCRIPT_GAMEPAD_CAPACITY = 4,
        CUE_SCRIPT_GAMEPAD_BUTTON_CAPACITY = 16,
        CUE_SCRIPT_GAMEPAD_AXIS_CAPACITY = 6
    };

    typedef struct CueScriptGamepadInput
    {
        uint32_t isConnected;
        uint8_t buttons[CUE_SCRIPT_GAMEPAD_BUTTON_CAPACITY];
        float axes[CUE_SCRIPT_GAMEPAD_AXIS_CAPACITY];
    } CueScriptGamepadInput;

    // 名前付き Action の二軸値と down / pressed / released を ABI v10 で返す
    typedef struct CueScriptInputAction
    {
        float x;
        float y;
        uint32_t flags;
    } CueScriptInputAction;

    enum
    {
        CUE_SCRIPT_INPUT_CONTROL_KEY = 0,
        CUE_SCRIPT_INPUT_CONTROL_MOUSE_BUTTON = 1,
        CUE_SCRIPT_INPUT_CONTROL_MOUSE_AXIS = 2,
        // code は上位 8 bit が Controller Slot、下位 8 bit が GamepadControlCode
        CUE_SCRIPT_INPUT_CONTROL_GAMEPAD = 3
    };

    enum
    {
        CUE_SCRIPT_ASSET_TEXTURE = 0,
        CUE_SCRIPT_ASSET_MATERIAL = 1,
        CUE_SCRIPT_ASSET_MODEL = 2,
        CUE_SCRIPT_ASSET_LOADING = 0,
        CUE_SCRIPT_ASSET_READY = 1,
        CUE_SCRIPT_ASSET_FAILED = 2,
        CUE_SCRIPT_ASSET_CANCELLED = 3
    };

    enum
    {
        CUE_SCRIPT_TABLE_ITEMS = 4,
        CUE_SCRIPT_TABLE_ITEM_NAMES = 5,
        CUE_SCRIPT_TABLE_ENEMIES = 6
    };

    // ABI 27。Script は Runtime や描画モジュールの型に依存せず、宣言された種別を明示する
    typedef enum CueScriptAnimationParameterKind
    {
        CUE_SCRIPT_ANIMATION_FLOAT = 0,
        CUE_SCRIPT_ANIMATION_INT = 1,
        CUE_SCRIPT_ANIMATION_BOOL = 2,
        CUE_SCRIPT_ANIMATION_TRIGGER = 3
    } CueScriptAnimationParameterKind;

    // ABI 14 の読込結果。text は現在の Game Session から借用する。found=0 の場合、行は返さない
    typedef struct CueScriptTableRow
    {
        CueScriptString text;
        int32_t attack;
        int32_t price;
        uint32_t found;
    } CueScriptTableRow;

    // ABI 16 の読込結果。text と en は Session から呼出中だけ借用する。英語列がなければ en は空
    typedef struct CueScriptTableRowV2
    {
        CueScriptString text;
        CueScriptString en;
        int32_t attack;
        int32_t price;
        int32_t hp;
        int32_t attackIntervalMs;
        uint32_t found;
    } CueScriptTableRowV2;

    typedef struct CueScriptTransform
    {
        float position[3];
        float rotation[4];
        float scale[3];
    } CueScriptTransform;

    enum
    {
        CUE_SCRIPT_TRANSFORM_POSITION = 0,
        CUE_SCRIPT_TRANSFORM_SCALE = 1,
        CUE_SCRIPT_TRANSFORM_SET = 0,
        CUE_SCRIPT_TRANSFORM_ADD = 1,
        CUE_SCRIPT_TRANSFORM_MULTIPLY = 2,
        CUE_SCRIPT_TRANSFORM_TRANSLATE = 3
    };

    // 座標の操作を一度の呼出で検証・反映する。TRANSLATE は value の全軸を使う
    typedef struct CueScriptTransformChange
    {
        uint32_t field;
        uint32_t axis;
        uint32_t operation;
        float value[3];
    } CueScriptTransformChange;

    // ABI 35。画面座標は入力と同じく描画領域の左上を原点とする
    typedef struct CueScriptCameraRay
    {
        float origin[3];
        float direction[3];
        uint32_t isValid;
    } CueScriptCameraRay;

    typedef struct CueScriptScreenPoint
    {
        float position[2];
        float depth;
        uint32_t isValid;
        uint32_t isInFrustum;
    } CueScriptScreenPoint;

    // ABI 33。経路の評価結果だけを複写し、制御点や ECS の参照を Module に渡さない
    typedef struct CueScriptSpline
    {
        double length;
        uint32_t isClosed;
    } CueScriptSpline;

    typedef struct CueScriptSplineSample
    {
        float position[3];
        float tangent[3];
    } CueScriptSplineSample;

    // ABI 34。既存の距離評価の出力サイズを変えず、前回からの移動区間を値で渡す
    typedef struct CueScriptSplineTravel
    {
        CueScriptSplineSample sample;
        double startDistance;
        double distance;
        double length;
        double duration;
        uint64_t loops;
        uint64_t markerCrossings;
        uint32_t isFinished;
        uint32_t loop;
    } CueScriptSplineTravel;

    typedef struct CueScriptCamera
    {
        float verticalFovRadians;
        float nearClip;
        float farClip;
    } CueScriptCamera;

    // ABI 37。カメラのローカル振幅と再生条件だけを値で渡す
    typedef struct CueScriptCameraShake
    {
        float translation[3];
        float rotationDegrees[3];
        double frequencyHz;
        double durationSeconds;
        double decay;
    } CueScriptCameraShake;

    typedef struct CueScriptMeshRenderer
    {
        char assetId[CUE_SCRIPT_MESH_ID_CAPACITY];
        uint32_t assetIdSize;
    } CueScriptMeshRenderer;

    // ABI 26。線分は Local、RGB は線形、角度の単位は度。影や Transform は保持する
    typedef struct CueScriptVisual
    {
        uint32_t component;
        float color[4];
        float start[3];
        float end[3];
        float intensity;
        float range;
        float inner;
        float outer;
    } CueScriptVisual;

    enum CueScriptVisualComponent
    {
        CUE_VISUAL_POINT = 1,
        CUE_VISUAL_DIRECTIONAL,
        CUE_VISUAL_SPOT,
        CUE_VISUAL_LINE
    };

    enum CueScriptReplacement
    {
        CUE_VISUAL_STATUS,
        CUE_VISUAL_REPLACE,
        CUE_VISUAL_CANCEL,
        CUE_VISUAL_CLEAR
    };

    enum CueScriptReplacementState
    {
        CUE_VISUAL_IDLE,
        CUE_VISUAL_LOADING,
        CUE_VISUAL_CPU_READY,
        CUE_VISUAL_GPU_PENDING,
        CUE_VISUAL_APPLIED,
        CUE_VISUAL_FAILED,
        CUE_VISUAL_CANCELLED
    };

    typedef struct CueScriptUpdateContext
    {
        int64_t deltaNanoseconds;
        uint64_t tick;
    } CueScriptUpdateContext;

    typedef struct CueScriptPropertyValue
    {
        uint32_t kind;
        double number;
        uint32_t boolean;
    } CueScriptPropertyValue;

    // ABI 9 の追加値。旧 ABI の by-value 引数は拡張しない
    typedef struct CueScriptPropertyData
    {
        CueScriptString text;
        float vector[4];
    } CueScriptPropertyData;

    typedef struct CueScriptPropertyOption
    {
        CueScriptString id;
        CueScriptString displayName;
    } CueScriptPropertyOption;

    typedef struct CueScriptTypeInfo
    {
        CueScriptString typeId;
        CueScriptString displayName;
        uint32_t schemaVersion;
        uint32_t propertyCount;
    } CueScriptTypeInfo;

    typedef struct CueScriptPropertyInfo
    {
        CueScriptString propertyId;
        CueScriptString displayName;
        CueScriptPropertyValue defaultValue;
        // ABI 6 から追加する。旧 Module はここまでの従来領域だけを書き込む
        uint32_t isEditable;
        uint32_t isPersistent;
        // ABI 9 の Module は追加の既定値と列挙選択肢数を書き込む
        CueScriptPropertyData data;
        uint32_t optionCount;
        // ABI 13 で追加する。Asset の候補を絞る種別で、3 は汎用の Asset 参照
        uint32_t assetKind;
        // ABI 29。文字列の借用期間は propertyId と同じ。要素数 0 は単一項目を表す
        double minimum;
        double maximum;
        uint32_t isInteger;
        uint32_t isHidden;
        uint32_t elementIndex;
        uint32_t elementCount;
        CueScriptString heading;
        CueScriptString description;
        CueScriptString previousId;
    } CueScriptPropertyInfo;

    typedef uint64_t CueScriptInstance;

    // ABI 20 では列挙型と真偽値も固定幅で渡す
    typedef struct CueScriptDisplaySettings
    {
        uint32_t width, height, maxFps, mode, monitor, refreshHz;
        uint32_t aspectWidth, aspectHeight, vsync, tearing;
    } CueScriptDisplaySettings;

    // ABI 21 は機能ごとの状態だけを値で返し、機器の Handle や Host 実装には依存しない
    typedef struct CueScriptHardwareStatus
    {
        uint32_t isSupported, isAvailable, isRequested, isEnabled, reason;
    } CueScriptHardwareStatus;

    // ABI 29。名前とソースは呼出中だけ借用する。計測先は開始と終了で同じ値を受け渡す
    typedef struct CueScriptProfileZone
    {
        CueScriptInstance instance;
        CueScriptString name;
        CueScriptString file;
        uint32_t line;
        uint32_t zoneId;
        uint64_t connection;
        uint64_t value;
        uint32_t active;
    } CueScriptProfileZone;

    // World や Component の Pointer は公開せず、世代付き Handle と所有値で操作する
    typedef struct CueScriptEngineApi
    {
        uint32_t abiVersion;
        uint32_t structSize;
        void *context;
        CueScriptStatus(CUE_SCRIPT_CALL *is_alive)(void *, CueScriptEntity, uint32_t *);
        CueScriptStatus(CUE_SCRIPT_CALL *get_transform)(void *, CueScriptEntity, CueScriptTransform *);
        CueScriptStatus(CUE_SCRIPT_CALL *set_transform)(void *, CueScriptEntity, const CueScriptTransform *);
        CueScriptStatus(CUE_SCRIPT_CALL *find_by_name)(void *, CueScriptSceneInstance, CueScriptString,
                                                       CueScriptEntity *);
        CueScriptStatus(CUE_SCRIPT_CALL *report)(void *, uint32_t, CueScriptString);
        CueScriptStatus(CUE_SCRIPT_CALL *get_camera)(void *, CueScriptEntity, CueScriptCamera *);
        CueScriptStatus(CUE_SCRIPT_CALL *get_mesh_renderer)(void *, CueScriptEntity, CueScriptMeshRenderer *);
        CueScriptStatus(CUE_SCRIPT_CALL *find_script)(void *, CueScriptEntity, CueScriptString, CueScriptString,
                                                       CueScriptInstance *);
        CueScriptStatus(CUE_SCRIPT_CALL *get_scene_instance)(void *, CueScriptEntity, CueScriptSceneInstance *);
        CueScriptStatus(CUE_SCRIPT_CALL *change_transform)(void *, CueScriptEntity, const CueScriptTransformChange *);
        CueScriptStatus(CUE_SCRIPT_CALL *request_asset)(void *, CueScriptEntity, CueScriptString, uint32_t,
                                                         CueScriptAssetRequest *);
        CueScriptStatus(CUE_SCRIPT_CALL *asset_status)(void *, CueScriptEntity, CueScriptAssetRequest, uint32_t *);
        CueScriptStatus(CUE_SCRIPT_CALL *cancel_asset)(void *, CueScriptEntity, CueScriptAssetRequest);
        CueScriptStatus(CUE_SCRIPT_CALL *release_asset)(void *, CueScriptEntity, CueScriptAssetRequest);
        // 発行元 Scene の参照を描画対象へ割り当てる。空の Request は既定 Material へ戻す
        CueScriptStatus(CUE_SCRIPT_CALL *set_base_color_texture)(void *, CueScriptEntity, CueScriptEntity,
                                                                   CueScriptAssetRequest);
        // 末尾の任意機能。structSize に含まれる場合だけ、通常要求より低い優先度で読み始める
        CueScriptStatus(CUE_SCRIPT_CALL *prefetch_asset)(void *, CueScriptEntity, CueScriptString, uint32_t,
                                                          CueScriptAssetRequest *);
        CueScriptStatus(CUE_SCRIPT_CALL *read_input)(void *, CueScriptInput *);
        CueScriptStatus(CUE_SCRIPT_CALL *set_main_camera)(void *, CueScriptEntity);
        CueScriptStatus(CUE_SCRIPT_CALL *get_main_camera)(void *, CueScriptEntity *);
        CueScriptStatus(CUE_SCRIPT_CALL *set_camera)(void *, CueScriptEntity, const CueScriptCamera *);
        CueScriptStatus(CUE_SCRIPT_CALL *find_by_id)(void *, CueScriptSceneInstance, CueScriptString,
                                                   CueScriptEntity *);
        CueScriptStatus(CUE_SCRIPT_CALL *set_active)(void *, CueScriptEntity, uint32_t);
        CueScriptStatus(CUE_SCRIPT_CALL *destroy_entity)(void *, CueScriptEntity);
        CueScriptStatus(CUE_SCRIPT_CALL *set_parent)(void *, CueScriptEntity, CueScriptEntity);
        CueScriptStatus(CUE_SCRIPT_CALL *get_parent)(void *, CueScriptEntity, CueScriptEntity *);
        CueScriptStatus(CUE_SCRIPT_CALL *get_world_transform)(void *, CueScriptEntity, CueScriptTransform *);
        CueScriptStatus(CUE_SCRIPT_CALL *set_base_color)(void *, CueScriptEntity, const float *);
        CueScriptStatus(CUE_SCRIPT_CALL *set_material)(void *, CueScriptEntity, CueScriptEntity, CueScriptAssetRequest);
        CueScriptStatus(CUE_SCRIPT_CALL *request_scene)(void *, CueScriptEntity, CueScriptString, uint32_t,
                                                       CueScriptSceneRequest *);
        CueScriptStatus(CUE_SCRIPT_CALL *scene_load_status)(void *, CueScriptEntity, CueScriptSceneRequest, uint32_t *);
        CueScriptStatus(CUE_SCRIPT_CALL *loaded_scene)(void *, CueScriptEntity, CueScriptSceneRequest,
                                                      CueScriptSceneInstance *);
        CueScriptStatus(CUE_SCRIPT_CALL *cancel_scene_load)(void *, CueScriptEntity, CueScriptSceneRequest);
        CueScriptStatus(CUE_SCRIPT_CALL *unload_scene)(void *, CueScriptEntity, CueScriptSceneInstance);
        CueScriptStatus(CUE_SCRIPT_CALL *read_input_action)(void *, CueScriptString, CueScriptInputAction *);
        CueScriptStatus(CUE_SCRIPT_CALL *rebind_input_action)(void *, CueScriptString, uint32_t, uint32_t, uint32_t);
        // ABI 12 の Object 状態取得。古い Module はここまでの Table を借用する
        CueScriptStatus(CUE_SCRIPT_CALL *get_active)(void *, CueScriptEntity, uint32_t *);
        // ABI 14 のテーブル照会。行 ID が空の場合はテーブル ID と種別だけを検証する
        CueScriptStatus(CUE_SCRIPT_CALL *read_table_row)(void *, CueScriptString, uint32_t, CueScriptString,
                                                         CueScriptTableRow *);
        // ABI 16 のテーブル照会。既存の行構造と公開済み関数の配置は維持する
        CueScriptStatus(CUE_SCRIPT_CALL *read_table_row_v2)(void *, CueScriptString, uint32_t, CueScriptString,
                                                            CueScriptTableRowV2 *);
        CueScriptStatus(CUE_SCRIPT_CALL *game_ui)(void *, const CueScriptUiWidget *, uint32_t *);
        // ABI 17 の音声操作。ID は呼出中だけ借用し、再生・読込の完了は待たない
        CueScriptStatus(CUE_SCRIPT_CALL *play_sound)(void *, CueScriptString, float);
        CueScriptStatus(CUE_SCRIPT_CALL *set_audio_volume)(void *, uint32_t, float);
        // ABI 18 の物理操作。既存 Table の配置を変えず末尾に追加する
        CueScriptStatus(CUE_SCRIPT_CALL *raycast)(void *, CueScriptEntity, const float *, const float *, float,
                                                  uint32_t, CueScriptRayHit *);
        CueScriptStatus(CUE_SCRIPT_CALL *add_force)(void *, CueScriptEntity, const float *);
        CueScriptStatus(CUE_SCRIPT_CALL *add_impulse)(void *, CueScriptEntity, const float *);
        CueScriptStatus(CUE_SCRIPT_CALL *get_ui_value)(void *, CueScriptEntity, float *);
        CueScriptStatus(CUE_SCRIPT_CALL *set_ui_value)(void *, CueScriptEntity, float);
        CueScriptStatus(CUE_SCRIPT_CALL *play_animation)(void *, CueScriptEntity, uint32_t, float, float, float, uint32_t);
        CueScriptStatus(CUE_SCRIPT_CALL *set_animation_playing)(void *, CueScriptEntity, uint32_t);
        CueScriptStatus(CUE_SCRIPT_CALL *seek_animation)(void *, CueScriptEntity, float);
        CueScriptStatus(CUE_SCRIPT_CALL *read_gamepads)(void *, CueScriptGamepadInput *, uint32_t);
        CueScriptStatus(CUE_SCRIPT_CALL *set_animation_speed)(void *, CueScriptEntity, float);
        CueScriptStatus(CUE_SCRIPT_CALL *physics_cast)(void *, CueScriptEntity, const CueScriptPhysicsCast *,
                                                       CueScriptRayHit *);
        CueScriptStatus(CUE_SCRIPT_CALL *overlap_box)(void *, CueScriptEntity, const float *, const float *,
                                                      uint32_t, uint32_t, void *, CueScriptOverlapCallback);
        CueScriptStatus(CUE_SCRIPT_CALL *get_display_settings)(void *, CueScriptDisplaySettings *);
        CueScriptStatus(CUE_SCRIPT_CALL *set_display_settings)(void *, const CueScriptDisplaySettings *);
        CueScriptStatus(CUE_SCRIPT_CALL *get_hardware_status)(void *, uint32_t, CueScriptHardwareStatus *);
        CueScriptStatus(CUE_SCRIPT_CALL *control_effect)(void *, CueScriptEntity, uint32_t, double, CueScriptString);
        // ABI 24 では配列を同期 Callback 中だけ借用する。未保存では受取関数を呼ばない
        CueScriptStatus(CUE_SCRIPT_CALL *list_save_slots)(void *, void *, CueScriptSlotsCallback);
        CueScriptStatus(CUE_SCRIPT_CALL *load_slot)(void *, uint32_t, void *, CueScriptBytesCallback);
        CueScriptStatus(CUE_SCRIPT_CALL *save_slot)(void *, uint32_t, const void *, uint64_t, uint32_t *);
        CueScriptStatus(CUE_SCRIPT_CALL *remove_slot)(void *, uint32_t, uint32_t *);
        CueScriptStatus(CUE_SCRIPT_CALL *read_pointer)(void *, CueScriptPointer *);
        CueScriptStatus(CUE_SCRIPT_CALL *input_profile)(void *, uint32_t, uint32_t);
        CueScriptStatus(CUE_SCRIPT_CALL *set_ui_text)(void *, CueScriptEntity, CueScriptString);
        // ABI 26。0 で状態照会、1 で目的地の変更、2 で移動を停止する
        CueScriptStatus(CUE_SCRIPT_CALL *navigation)(void *, CueScriptEntity, uint32_t, const float *, uint32_t *);
        // ABI 26。対象 Entity の音源だけに再生・停止・音量の変更を要求する
        CueScriptStatus(CUE_SCRIPT_CALL *control_audio_source)(void *, CueScriptEntity, uint32_t, float);
        // 動的に変更する描画設定。slot が -1 のときは Model 全体を交換する
        CueScriptStatus(CUE_SCRIPT_CALL *set_visual)(void *, CueScriptEntity, const CueScriptVisual *);
        CueScriptStatus(CUE_SCRIPT_CALL *visual_asset)(void *, CueScriptEntity, int32_t, uint32_t, CueScriptString,
                                                       uint32_t *);
        // ABI 27。名前は呼び出し中だけ借用する。Int32 の精度を失わないよう値は double で渡す
        CueScriptStatus(CUE_SCRIPT_CALL *set_animation_parameter)(void *, CueScriptEntity, CueScriptString, uint32_t,
                                                                  double);
        // ABI 28。同期呼出やイベント購読で実行中の Instance を診断の発信元として渡す
        CueScriptStatus(CUE_SCRIPT_CALL *report_instance)(void *, CueScriptInstance, uint32_t, CueScriptString);
        // ABI 29。Object ID と名前を複写し、構造変更を次の World 確定境界へ予約する
        CueScriptStatus(CUE_SCRIPT_CALL *create_object)(void *, CueScriptEntity, CueScriptString, CueScriptString);
        CueScriptStatus(CUE_SCRIPT_CALL *change_component)(void *, CueScriptEntity, uint32_t, uint32_t);
        // 計測しない場合は null。開始 1 / 終了 0。同じ Thread で対を閉じる
        void(CUE_SCRIPT_CALL *script_profile)(void *, CueScriptProfileZone *, uint32_t);
        CueScriptStatus(CUE_SCRIPT_CALL *draw_ui)(void *, const CueScriptUiShape *);
        CueScriptStatus(CUE_SCRIPT_CALL *styled_ui)(void *, const CueScriptUiWidget *, const CueScriptUiStyle *,
                                                    uint32_t *);
        CueScriptStatus(CUE_SCRIPT_CALL *draw_polygon)(void *, const CueScriptUiPoint *, uint32_t, CueScriptUiColor,
                                                      float, uint32_t);
        CueScriptStatus(CUE_SCRIPT_CALL *draw_image)(void *, const CueScriptUiImage *);
        // ABI 32。値は呼出中のみ借用し、nullptr と成分数 0 の組で上書きを解除する
        CueScriptStatus(CUE_SCRIPT_CALL *set_material_parameter)(void *, CueScriptEntity, int32_t, CueScriptString,
                                                                 const float *, uint32_t);
        // ABI 33。距離と出力は World 空間。出力先は呼び出し中だけ借用する
        CueScriptStatus(CUE_SCRIPT_CALL *get_spline)(void *, CueScriptEntity, CueScriptSpline *);
        CueScriptStatus(CUE_SCRIPT_CALL *sample_spline)(void *, CueScriptEntity, double, CueScriptSplineSample *);
        // ABI 34。累積秒数の組と任意のマーカー名を受け取る
        CueScriptStatus(CUE_SCRIPT_CALL *travel_spline)(void *, CueScriptEntity, double, double, CueScriptString,
                                                        CueScriptSplineTravel *);
        // ABI 35。World のメインカメラと有効な描画領域に対して変換する
        CueScriptStatus(CUE_SCRIPT_CALL *screen_point_to_ray)(void *, float, float, CueScriptCameraRay *);
        CueScriptStatus(CUE_SCRIPT_CALL *world_to_screen_point)(void *, float, float, float, CueScriptScreenPoint *);
        // ABI 36。旧版の即時切り替えは残し、補間に使う秒数を末尾の関数にだけ渡す
        CueScriptStatus(CUE_SCRIPT_CALL *blend_main_camera)(void *, CueScriptEntity, double);
        // ABI 37。ID は World 内でのみ有効。停止時に ID を省略した場合だけ全停止
        CueScriptStatus(CUE_SCRIPT_CALL *play_camera_shake)(void *, const CueScriptCameraShake *, int32_t *);
        CueScriptStatus(CUE_SCRIPT_CALL *stop_camera_shake)(void *, const int32_t *);
        // Event の発行元と購読者を区別し、単発音を実際の発音元の貸出に結び付ける
        CueScriptStatus(CUE_SCRIPT_CALL *play_entity_sound)(void *, CueScriptEntity, CueScriptString, float);
        // ABI 39。要求の状態と破棄には Scene の照会・取消入口を共用する
        CueScriptStatus(CUE_SCRIPT_CALL *prepare_pool)(void *, CueScriptEntity, CueScriptString, int32_t, int32_t,
                                                       int32_t, CueScriptSceneRequest *);
        CueScriptStatus(CUE_SCRIPT_CALL *pool_info)(void *, CueScriptEntity, CueScriptSceneRequest, CueScriptPoolInfo *);
        CueScriptStatus(CUE_SCRIPT_CALL *acquire_pool)(void *, CueScriptEntity, CueScriptSceneRequest, CueScriptEntity *);
        CueScriptStatus(CUE_SCRIPT_CALL *return_to_pool)(void *, CueScriptEntity, uint32_t *);
        // ABI 40。文字列は呼出中のみ借用し、発行元の Scene 内で ID を解決する
        CueScriptStatus(CUE_SCRIPT_CALL *timeline)(void *, CueScriptEntity, CueScriptString, uint32_t, double,
                                                  uint32_t, CueScriptTimelineInfo *);
    } CueScriptEngineApi;

    // ABI 29。更新とイベントの購読を生成時に決定する。phase には先頭の四種類のうち一つだけを渡す
    enum
    {
        CUE_SCRIPT_FIXED_UPDATE = 1u << 0,
        CUE_SCRIPT_LATE_UPDATE = 1u << 1,
        CUE_SCRIPT_APPLICATION_FOCUS = 1u << 2,
        CUE_SCRIPT_APPLICATION_PAUSE = 1u << 3,
        CUE_SCRIPT_UPDATE = 1u << 4,
        CUE_SCRIPT_COLLISION = 1u << 5,
        CUE_SCRIPT_ANIMATION = 1u << 6,
        CUE_SCRIPT_EFFECT = 1u << 7,
        CUE_SCRIPT_TIMELINE = 1u << 8,
        CUE_SCRIPT_ALL_CALLBACKS = (1u << 9) - 1
    };

    // context は Module 自身を借用する。Unload の前に全 Instance を destroy し、この Table を失効させる
    typedef struct CueScriptModuleApi
    {
        uint32_t abiVersion;
        uint32_t structSize;
        uint32_t pointerSize;
        uint32_t configuration;
        void *context;
        uint32_t(CUE_SCRIPT_CALL *type_count)(void *);
        CueScriptStatus(CUE_SCRIPT_CALL *type_info)(void *, uint32_t, CueScriptTypeInfo *);
        CueScriptStatus(CUE_SCRIPT_CALL *property_info)(void *, uint32_t, uint32_t, CueScriptPropertyInfo *);
        CueScriptStatus(CUE_SCRIPT_CALL *create)(void *, uint32_t, CueScriptInstance *);
        CueScriptStatus(CUE_SCRIPT_CALL *set_property)(void *, CueScriptInstance, CueScriptString,
                                                       CueScriptPropertyValue);
        CueScriptStatus(CUE_SCRIPT_CALL *start)(void *, CueScriptInstance, const CueScriptEngineApi *, CueScriptEntity);
        CueScriptStatus(CUE_SCRIPT_CALL *update)(void *, CueScriptInstance, const CueScriptEngineApi *, CueScriptEntity,
                                                 CueScriptUpdateContext);
        CueScriptStatus(CUE_SCRIPT_CALL *stop)(void *, CueScriptInstance, const CueScriptEngineApi *, CueScriptEntity);
        CueScriptStatus(CUE_SCRIPT_CALL *destroy)(void *, CueScriptInstance);
        CueScriptStatus(CUE_SCRIPT_CALL *set_active)(void *, CueScriptInstance, uint32_t);
        CueScriptStatus(CUE_SCRIPT_CALL *set_extended_property)(void *, CueScriptInstance, CueScriptString, uint32_t,
                                                                const CueScriptPropertyData *);
        CueScriptStatus(CUE_SCRIPT_CALL *property_option)(void *, uint32_t, uint32_t, uint32_t,
                                                          CueScriptPropertyOption *);
        // ABI 11 の Lifecycle 入口。Engine は全 Script の start が済んだ後に enable を呼ぶ
        CueScriptStatus(CUE_SCRIPT_CALL *enable)(void *, CueScriptInstance, const CueScriptEngineApi *, CueScriptEntity);
        CueScriptStatus(CUE_SCRIPT_CALL *disable)(void *, CueScriptInstance, const CueScriptEngineApi *, CueScriptEntity);
        // ABI 15 の入口。Jolt の型やポインタを使用せず固定 Tick の実行文脈を渡す
        CueScriptStatus(CUE_SCRIPT_CALL *collision)(void *, CueScriptInstance, const CueScriptEngineApi *,
                                                    CueScriptEntity, CueScriptUpdateContext, CueScriptCollisionEvent);
        // ABI 23 では所有側の Tick で通過した Clip 番号とイベント番号を順番に渡す
        CueScriptStatus(CUE_SCRIPT_CALL *animation_event)(void *, CueScriptInstance, const CueScriptEngineApi *,
                                                         CueScriptEntity, CueScriptUpdateContext, uint32_t, uint32_t);
        // ABI 25 では Script が全て停止中でも更新の先頭で返却待ちの空き Page を処理する
        void(CUE_SCRIPT_CALL *begin_update)(void *, uint32_t);
        // ABI 26 の通知は対象 Entity の有効な Script にだけ発生順で渡す
        CueScriptStatus(CUE_SCRIPT_CALL *effect_event)(void *, CueScriptInstance, const CueScriptEngineApi *,
                                                      CueScriptEntity, CueScriptUpdateContext, uint32_t);
        // ABI 29。生成済みの Instance から購読一覧を一度だけ取得し、該当する処理だけを呼ぶ
        CueScriptStatus(CUE_SCRIPT_CALL *callback_mask)(void *, CueScriptInstance, uint32_t *);
        CueScriptStatus(CUE_SCRIPT_CALL *phase)(void *, CueScriptInstance, const CueScriptEngineApi *, CueScriptEntity,
                                                CueScriptUpdateContext, uint32_t, uint32_t);
        // ABI 29。Hot Reload 時だけ使用し、文字列は次の呼出しまでに Host が複写する
        CueScriptStatus(CUE_SCRIPT_CALL *read_property)(void *, CueScriptInstance, uint32_t, CueScriptPropertyValue *,
                                                        CueScriptPropertyData *);
        // ABI 41。対象への割り当てとは独立に、同じ Scene 実体の購読者だけに配送する
        CueScriptStatus(CUE_SCRIPT_CALL *timeline_event)(void *, CueScriptInstance, const CueScriptEngineApi *,
                                                         CueScriptEntity, CueScriptUpdateContext,
                                                         const CueScriptTimelineEvent *);
    } CueScriptModuleApi;

    // Export 名は CueScriptGetModule。Module の登録を構築する例外もこの境界内で Status に変換する
    typedef CueScriptStatus(CUE_SCRIPT_CALL *CueScriptGetModuleFunction)(uint32_t, CueScriptModuleApi *);

#ifdef __cplusplus
}
#endif
