#pragma once

#include <cstdint>

#include <Foundation/Result.h>
#include <Math/Transform.h>
#include <Script/Abi.h>

namespace cue
{
class Behaviour;
class GameObjectRef;

/// @brief Behaviour の Entity にある Local Transform を同期操作する窓口
/// World の Owner Thread の Script Callback 中に利用する。ECS の Component を借用しない
class ScriptTransform final
{
  public:
    class Vector;
    class Rotation;

    /// @brief 一軸の変更をその場で適用する。演算子での失敗は現在の Callback に記録する
    class Axis final
    {
      public:
        /// @brief 軸の窓口を Script Callback の外へコピーさせない
        Axis(const Axis &) = delete;
        /// @brief 軸の所属を変更させない
        Axis &operator=(const Axis &) = delete;
        /// @brief 現在の座標を所有値として返す
        [[nodiscard]] Result<float> get() const;
        /// @brief この軸だけを検証して置き換える
        [[nodiscard]] Result<void> set(float a_value) const;
        /// @brief 現在値への加算を一度の ABI 呼出で反映する
        [[nodiscard]] Result<void> add(float a_value) const;
        /// @brief 現在値に倍率を掛けて検証する
        [[nodiscard]] Result<void> multiply(float a_factor) const;
        /// @brief 設定の失敗を Callback に記録する
        void operator=(float a_value) const;
        /// @brief 加算の失敗を Callback に記録する
        void operator+=(float a_value) const;
        /// @brief 減算の失敗を Callback に記録する
        void operator-=(float a_value) const;
        /// @brief 倍率変更の失敗を Callback に記録する
        void operator*=(float a_factor) const;

      private:
        friend class Vector;
        /// @brief 所属するベクトルと軸を固定する
        Axis(const Vector &a_vector, std::uint32_t a_axis) noexcept;
        /// @brief 固定した軸にだけ指定の操作を適用する
        [[nodiscard]] Result<void> change(std::uint32_t a_operation, float a_value) const;

        const Vector &m_vector;
        std::uint32_t m_axis;
    };

    /// @brief 位置または Scale の三軸を公開する
    class Vector final
    {
      public:
        /// @brief 位置と Scale の窓口を別の Behaviour へコピーさせない
        Vector(const Vector &) = delete;
        /// @brief ベクトルの所属を変更させない
        Vector &operator=(const Vector &) = delete;
        /// @brief 数学関数に渡せる三軸の所有値を返す
        [[nodiscard]] Result<math::float3> get() const;

        Axis x;
        Axis y;
        Axis z;

      private:
        friend class ScriptTransform;
        friend class Axis;
        /// @brief 対象となる Transform とフィールドを固定する
        Vector(const ScriptTransform &a_transform, std::uint32_t a_field) noexcept;

        const ScriptTransform &m_transform;
        std::uint32_t m_field;
    };

    /// @brief Script Callback 中に固定軸まわりの相対回転を度数で適用する窓口
    class RotationAxis final
    {
      public:
        /// @brief 軸の窓口を別の Behaviour にコピーさせない
        RotationAxis(const RotationAxis &) = delete;
        /// @brief 軸の所属を変更させない
        RotationAxis &operator=(const RotationAxis &) = delete;
        /// @brief 差分回転を現在の姿勢に合成する。失敗時は旧値を保持する
        [[nodiscard]] Result<void> add(float a_degrees) const;
        /// @brief 正方向へ回転し、失敗は現在の Callback に記録する
        void operator+=(float a_degrees) const;
        /// @brief 逆方向へ回転し、失敗は現在の Callback に記録する
        void operator-=(float a_degrees) const;

      private:
        friend class Rotation;
        /// @brief 所属する Transform と固定軸を保持する
        RotationAxis(const ScriptTransform &a_transform, std::uint32_t a_axis) noexcept;

        const ScriptTransform &m_transform;
        std::uint32_t m_axis;
    };

    /// @brief Quaternion で保持する姿勢に対し、X・Y・Z の固定軸を公開する
    class Rotation final
    {
      public:
        RotationAxis x;
        RotationAxis y;
        RotationAxis z;

      private:
        friend class ScriptTransform;
        /// @brief 三軸を同じ Transform に紐付ける
        explicit Rotation(const ScriptTransform &a_transform) noexcept;
    };

    /// @brief 所属 Entity の Local Transform を所有値として取得し、失敗時は cue::Error を送出する
    [[nodiscard]] math::floatTransform get() const;
    /// @brief 代入先が要求する Local Transform を所有値として取得し、失敗時は cue::Error を送出する
    [[nodiscard]] operator math::floatTransform() const;
    /// @brief Transform の取得失敗を呼出側で扱えるよう Result を返す
    [[nodiscard]] Result<math::floatTransform> try_get() const;
    /// @brief 全項目を一度に置き換え、失敗時は旧値を保持して cue::Error を送出する
    void set(const math::floatTransform &a_value) const;
    /// @brief 全項目を一度に置き換え、失敗時は旧値と診断を保つ
    [[nodiscard]] Result<void> try_set(const math::floatTransform &a_value) const;
    /// @brief Local Position の指定軸を相対移動し、失敗時は cue::Error を送出する。省略軸は移動しない
    void translate(float a_x, float a_y = 0.0f, float a_z = 0.0f) const;
    /// @brief Local Position の全軸を同時に移動し、失敗時は cue::Error を送出する
    void translate(math::float3 a_offset) const;
    /// @brief 相対移動を試み、失敗時は旧値と診断を保つ。省略軸は移動しない
    [[nodiscard]] Result<void> try_translate(float a_x, float a_y = 0.0f, float a_z = 0.0f) const;
    /// @brief 移動ベクトルを検証し、全軸を一度に反映する。失敗時は旧値を保つ
    [[nodiscard]] Result<void> try_translate(math::float3 a_offset) const;

    Vector position;
    Vector scale;
    Rotation rotate;

  private:
    friend class Behaviour;
    friend class GameObjectRef;
    /// @brief Behaviour ごとに窓口を生成する。Entity は Callback が決める
    explicit ScriptTransform(Behaviour &a_owner) noexcept;
    /// @brief 別の Entity の Transform を操作する。対象の世代は操作ごとに確認する
    explicit ScriptTransform(const GameObjectRef &a_object) noexcept;
    /// @brief 借用中の GameObject を使い、一度の呼出で変更を適用する
    [[nodiscard]] Result<void> change(const CueScriptTransformChange &a_change) const;
    /// @brief 演算子の失敗を現在の Callback の終了結果へ伝える
    void remember(Result<void> a_result) const;

    Behaviour *m_owner = nullptr;
    const GameObjectRef *m_object = nullptr;
};

namespace math
{
/// @brief Script の位置または Scale の現在値を取得して長さを求める
/// World の Owner Thread の Script Callback 中に利用する。値の取得失敗時は cue::Error を送出する
[[nodiscard]] float length(const ScriptTransform::Vector &a_value);
} // namespace math
} // namespace cue
