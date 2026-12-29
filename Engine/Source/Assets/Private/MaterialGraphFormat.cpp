#include "MaterialGraphFormat.h"

#include <charconv>
#include <utility>

namespace cue::detail
{
namespace
{
// 固定順で保存するため、未接続のピンや空の名前を含めても要素境界が変わらない
class Reader final
{
  public:
    /// @brief 変換中のみ Material のフィールドを借用する
    explicit Reader(std::string_view a_text) : m_text(a_text)
    {
    }

    /// @brief 要素数の上限を確認した後にだけ領域を確保する
    bool read(MaterialGraph &a_graph)
    {
        std::uint32_t size = 0;
        if (!read_values(a_graph.outputs) || !read_nodes(a_graph.nodes) || !number(size) ||
            size > k_maxMaterialFunctions)
        {
            return false;
        }
        a_graph.functions.resize(size);
        for (auto &function : a_graph.functions)
        {
            if (!name(function.name) || !number(function.output) || !read_nodes(function.nodes))
            {
                return false;
            }
        }
        if (!number(size) || size > k_maxMaterialInstructions)
        {
            return false;
        }
        a_graph.overrides.resize(size);
        for (auto &entry : a_graph.overrides)
        {
            if (!name(entry.name) || !read_values(entry.value))
            {
                return false;
            }
        }
        // 旧版の末尾はインスタンス一覧。未接続の場合は追記せず同じ表現で保存する
        if (!m_done && (token() != "opacity" || !number(a_graph.opacity) || a_graph.opacity >= a_graph.nodes.size()))
        {
            return false;
        }
        return m_done;
    }

  private:
    /// @brief 最後の値の後ろに空フィールドが余分にある場合も拒否する
    std::string_view token()
    {
        const auto end = m_text.find(',');
        const auto value = m_text.substr(0, end);
        m_done = end == std::string_view::npos;
        m_text.remove_prefix(m_done ? m_text.size() : end + 1);
        return value;
    }

    /// @brief 中間の空フィールドは名前のない通常ノードでのみ利用する
    bool name(std::string &a_name)
    {
        if (m_done)
        {
            return false;
        }
        const auto value = token();
        if (value.size() > k_maxMaterialNameBytes)
        {
            return false;
        }
        a_name = value;
        return true;
    }

    /// @brief 型の範囲外の値や余分な文字を検出する
    template <typename T>
    bool number(T &a_value)
    {
        const auto value = token();
        if (value.empty())
        {
            return false;
        }
        const auto *end = value.data() + value.size();
        const auto parsed = std::from_chars(value.data(), end, a_value);
        return parsed.ec == std::errc{} && parsed.ptr == end;
    }

    /// @brief 成分や入力の不足を検出する
    template <typename T>
    bool read_values(T &a_values)
    {
        for (auto &value : a_values)
        {
            if (!number(value))
            {
                return false;
            }
        }
        return true;
    }

    /// @brief 関数と表面出力の式を共通の書式で復元する
    bool read_nodes(std::vector<MaterialNode> &a_nodes)
    {
        std::uint32_t size = 0;
        if (!number(size) || size > k_maxMaterialInstructions)
        {
            return false;
        }
        a_nodes.resize(size);
        for (auto &node : a_nodes)
        {
            std::uint32_t op = 0;
            if (!number(op) || !number(node.width) || !number(node.slot) || !name(node.name) ||
                !read_values(node.inputs) || !read_values(node.value) || !read_values(node.position))
            {
                return false;
            }
            node.op = static_cast<MaterialOperation>(op);
        }
        return true;
    }

    std::string_view m_text;
    bool m_done = false;
};
} // namespace

Result<MaterialGraph> parse_material_graph(std::string_view a_text)
{
    MaterialGraph graph;
    Reader reader(a_text);
    if (!reader.read(graph) || graph == MaterialGraph{})
    {
        return Result<MaterialGraph>::failure({ErrorCategory::InvalidArgument, "MaterialGraph.format"});
    }
    auto program = compile_material_graph(graph);
    if (!program.has_value())
    {
        return Result<MaterialGraph>::failure(*program.try_error());
    }
    return Result<MaterialGraph>::success(std::move(graph));
}

std::string serialize_material_graph(const MaterialGraph &a_graph)
{
    std::string text;
    const auto number = [&](auto a_number)
    {
        // 最大値は uint32 の参照番号または有限の float の最短往復表記
        char buffer[64];
        const auto end = std::to_chars(buffer, buffer + sizeof(buffer), a_number).ptr;
        if (!text.empty())
        {
            text += ',';
        }
        text.append(buffer, end);
    };
    const auto values = [&](const auto &a_values)
    {
        for (const auto value : a_values)
        {
            number(value);
        }
    };
    const auto nodes = [&](const std::vector<MaterialNode> &a_nodes)
    {
        number(a_nodes.size());
        for (const auto &node : a_nodes)
        {
            number(static_cast<std::uint32_t>(node.op));
            number(node.width);
            number(node.slot);
            text += ',' + node.name;
            values(node.inputs);
            values(node.value);
            values(node.position);
        }
    };
    values(a_graph.outputs);
    nodes(a_graph.nodes);
    number(a_graph.functions.size());
    for (const auto &function : a_graph.functions)
    {
        text += ',' + function.name;
        number(function.output);
        nodes(function.nodes);
    }
    number(a_graph.overrides.size());
    for (const auto &entry : a_graph.overrides)
    {
        text += ',' + entry.name;
        values(entry.value);
    }
    if (a_graph.opacity != k_noMaterialInput)
    {
        text += ",opacity";
        number(a_graph.opacity);
    }
    return text;
}
} // namespace cue::detail
