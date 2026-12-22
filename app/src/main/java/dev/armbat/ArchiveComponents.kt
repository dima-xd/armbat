package dev.armbat

import android.content.ComponentName
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ActivityInfo
import android.content.pm.ApplicationInfo
import android.content.pm.ComponentInfo
import android.content.pm.PackageManager
import android.content.pm.ProviderInfo
import android.content.pm.ResolveInfo
import android.content.pm.ServiceInfo
import android.content.res.Resources

/**
 * The components an archive declares, answered as an installed package's are.
 *
 * The platform parses an archive's components but drops their intent filters,
 * which only the manifest carries (see [ApkManifest.componentFilters]); an
 * intent is matched against both. Read once; an archive that cannot be read
 * declares nothing.
 *
 * Every answer is a copy under [packageName], in its own copy of the
 * application [application] gives for the query's flags (asked once per
 * call), so a caller never holds what the next query returns.
 */
internal class ArchiveComponents(
    base: PackageManager,
    path: String?,
    resources: Resources?,
    private val packageName: String,
    private val application: (Int) -> ApplicationInfo,
) {
    /** A component and the filters its manifest gives it. */
    class Declared<T : ComponentInfo>(val info: T, val filters: List<ApkManifest.DeclaredFilter>)

    val activities: List<Declared<ActivityInfo>>
    val receivers: List<Declared<ActivityInfo>>
    val services: List<Declared<ServiceInfo>>
    val providers: List<Declared<ProviderInfo>>

    init {
        @Suppress("DEPRECATION")
        val archived = path?.let {
            runCatching {
                base.getPackageArchiveInfo(
                    it,
                    PackageManager.GET_ACTIVITIES or PackageManager.GET_RECEIVERS or
                        PackageManager.GET_SERVICES or PackageManager.GET_PROVIDERS or
                        PackageManager.GET_META_DATA,
                )
            }.getOrNull()
        }
        val filters = path?.let { ApkManifest.componentFilters(it, resources, useRoundIcon(base)) }.orEmpty()
        fun <T : ComponentInfo> declared(infos: Array<T>?, kind: ApkManifest.Kind) =
            infos?.map { Declared(it, filters[kind]?.get(it.name).orEmpty()) }.orEmpty()
        activities = declared(archived?.activities, ApkManifest.Kind.ACTIVITY)
        receivers = declared(archived?.receivers, ApkManifest.Kind.RECEIVER)
        services = declared(archived?.services, ApkManifest.Kind.SERVICE)
        providers = declared(archived?.providers, ApkManifest.Kind.PROVIDER)
        // An activity of an ordinary application never ranks above 0
        // (ComponentResolver.adjustPriority); the other kinds keep theirs.
        for (own in activities.flatMap { it.filters }) {
            own.filter.priority = minOf(own.filter.priority, 0)
        }
    }

    /** The component [name] names, as getActivityInfo and its siblings answer it. */
    fun <T : ComponentInfo> find(list: List<Declared<T>>, name: ComponentName?, flags: Int): T? {
        if (name == null || name.packageName != packageName) {
            return null
        }
        val found = list.firstOrNull { it.info.name == name.className && listed(it.info, flags) }
        return found?.let { answer(it.info, flags, application(flags)) }
    }

    /**
     * The archive's components an intent resolves to. An explicit intent names
     * its component and filters do not apply. Otherwise one answer per
     * component, from the first of its filters in manifest order that
     * matches, as the platform's resolver keeps it
     * (IntentResolver.buildResolveList), listed in the platform's [ORDER].
     * With MATCH_DEFAULT_ONLY a filter counts only if it has CATEGORY_DEFAULT,
     * for every kind of component, as the platform's resolvers read the flag.
     * The type is the intent's own, also next to a selector, as the platform
     * reads it: a content: URI is not resolved here.
     */
    fun <T : ComponentInfo> query(list: List<Declared<T>>, intent: Intent, flags: Int): List<ResolveInfo> {
        val matched = matched(intent)
        matched.component?.let { component ->
            return listOfNotNull(find(list, component, flags)?.let { resolved(it) })
        }
        val defaultOnly = flags and PackageManager.MATCH_DEFAULT_ONLY != 0
        val owner by lazy(LazyThreadSafetyMode.NONE) { application(flags) }
        val found = ArrayList<ResolveInfo>()
        for (declared in list) {
            if (!listed(declared.info, flags)) {
                continue
            }
            for (declaredFilter in declared.filters) {
                val filter = declaredFilter.filter
                val match = filter.match(
                    matched.action, intent.type, matched.scheme, matched.data,
                    matched.categories, TAG,
                )
                if (match < 0 || (defaultOnly && !filter.hasCategory(Intent.CATEGORY_DEFAULT))) {
                    continue
                }
                found += resolved(answer(declared.info, flags, owner)).apply {
                    priority = filter.priority
                    this.match = match
                    isDefault = filter.hasCategory(Intent.CATEGORY_DEFAULT)
                    if (flags and PackageManager.GET_RESOLVED_FILTER != 0) {
                        this.filter = IntentFilter(filter)
                    }
                    // The platform also copies the icon into the hidden
                    // iconResourceId, which apps are denied (max-target-o).
                    labelRes = declaredFilter.labelRes
                    nonLocalizedLabel = declaredFilter.nonLocalizedLabel
                    icon = declaredFilter.icon
                }
                break
            }
        }
        return found.sortedWith(ORDER)
    }

    /** The provider that serves [authority]; a provider may list several, separated by ';'. */
    fun provider(authority: String?, flags: Int): ProviderInfo? = providers.firstOrNull { declared ->
        listed(declared.info, flags) &&
            declared.info.authority?.split(';')?.contains(authority) == true
    }?.let { answer(it.info, flags, application(flags)) }

    /** The providers that run in [processName], or all of them for null. */
    fun providers(processName: String?, flags: Int): List<ProviderInfo> {
        val found = providers.filter {
            listed(it.info, flags) && (processName == null || it.info.processName == processName)
        }
        if (found.isEmpty()) {
            return emptyList()
        }
        val owner = application(flags)
        return found.map { answer(it.info, flags, owner) }
    }

    /** A copy of [info] in its own copy of [owner]. */
    @Suppress("UNCHECKED_CAST")
    private fun <T : ComponentInfo> answer(info: T, flags: Int, owner: ApplicationInfo): T {
        val copy = when (info) {
            is ActivityInfo -> ActivityInfo(info)
            is ServiceInfo -> ServiceInfo(info)
            is ProviderInfo -> ProviderInfo(info)
            else -> error("unexpected component ${info.javaClass}")
        } as T
        copy.packageName = packageName
        copy.applicationInfo = ApplicationInfo(owner)
        if (flags and PackageManager.GET_META_DATA == 0) {
            copy.metaData = null
        }
        return copy
    }

    private fun resolved(info: ComponentInfo) = ResolveInfo().apply {
        when (info) {
            is ActivityInfo -> activityInfo = info
            is ServiceInfo -> serviceInfo = info
            is ProviderInfo -> providerInfo = info
        }
    }

    companion object {
        private const val TAG = "ArchiveComponents"

        /** What the platform matches: the selector of an intent that names no component. */
        @JvmStatic
        fun matched(intent: Intent): Intent =
            if (intent.component == null) intent.selector ?: intent else intent

        /**
         * The order the platform gives a resolution of any component kind
         * (ComponentResolver.RESOLVE_PRIORITY_SORTER): priority, preferred
         * order, default category, match quality, system, then package name.
         */
        @JvmField
        val ORDER: Comparator<ResolveInfo> = compareByDescending<ResolveInfo> { it.priority }
            .thenByDescending { it.preferredOrder }
            .thenByDescending { it.isDefault }
            .thenByDescending { it.match }
            // ResolveInfo.system is hidden; the platform sets it from this flag.
            .thenByDescending { (component(it)?.applicationInfo?.flags ?: 0) and ApplicationInfo.FLAG_SYSTEM != 0 }
            .thenBy { component(it)?.packageName.orEmpty() }

        private fun component(info: ResolveInfo): ComponentInfo? =
            info.activityInfo ?: info.serviceInfo ?: info.providerInfo

        /**
         * The order of a provider list (ComputerEngine's sProviderInitOrderSorter):
         * descending initOrder, stable.
         */
        @JvmField
        val INIT_ORDER: Comparator<ProviderInfo> = compareByDescending { it.initOrder }

        /**
         * Whether the platform's parser reads a round icon first: the
         * framework's config_useRoundIcon, overlays included
         * (ParsingPackageUtils.readConfigUseRoundIcon).
         */
        private fun useRoundIcon(base: PackageManager): Boolean = runCatching {
            val framework = base.getResourcesForApplication("android")
            val id = framework.getIdentifier("config_useRoundIcon", "bool", "android")
            id != 0 && framework.getBoolean(id)
        }.getOrDefault(false)

        /**
         * A disabled component is listed only for MATCH_DISABLED_COMPONENTS, as
         * on a device; a component of a disabled application is disabled
         * (ComponentInfo.isEnabled).
         */
        private fun listed(info: ComponentInfo, flags: Int) =
            info.isEnabled || flags and PackageManager.MATCH_DISABLED_COMPONENTS != 0
    }
}
