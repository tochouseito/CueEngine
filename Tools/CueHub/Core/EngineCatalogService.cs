namespace Cue.Hub;

/// <summary>署名検証済み Catalog の Engine だけを列挙する。HttpClient は呼出側が所有する</summary>
public sealed class EngineCatalogService(HttpClient a_http, HubStateStore a_store, PackageVerifier a_verifier)
{
    public const string RepositoryUrl = DistributionClient.RepositoryUrl;
    private readonly DistributionCatalogService m_catalog = new(a_http, a_store, a_verifier);
    public string? LastWarning => m_catalog.LastWarning;

    /// <summary>正式版と Preview を含む最新 10 世代を取得する。取消時は保存済み一覧へ切り替えない</summary>
    public async Task<IReadOnlyList<PublishedRelease>> refresh_async(CancellationToken a_cancel, bool a_forceRefresh = false)
    {
        var catalog = await m_catalog.load_async(a_cancel, a_forceRefresh);
        return catalog.Engines.OrderByDescending(item => item.PublishedUtc)
            .ThenBy(item => item.Tag, StringComparer.Ordinal).ToArray();
    }
}
