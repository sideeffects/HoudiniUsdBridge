// Copyright 2024 Pixar
//
// Licensed under the terms set forth in the LICENSE.txt file available at
// https://openusd.org/license.


//------------------------------------------------------------------------------
// NOTE: This began as a copy of USD's hdPrman render pass scene index, but has
//       since diverged. The behaviour should still match upstream, so check
//       there for fixes, though they'll need porting by hand. The upstream
//       code now lives in:
//         third_party/renderman/plugin/hdPrman/
//             renderPassVisibilityAndMatteSceneIndexPlugin.cpp
//         pxr/imaging/hdsi/renderPassPruneSceneIndex.cpp
//
//       *Intentional* differences in behaviour:
//       - Camera Visibility removes "primary" from karma:object:rendervisibility,
//         and Matte sets karma:object:holdoutmode, instead of setting ri: primvars.
//       - An authored but empty membership expression matches nothing,
//         rather than disabling the collection.
//------------------------------------------------------------------------------


#include "BRAY_HdRenderPassSceneIndex.h"

#include <pxr/base/tf/smallVector.h>
#include <pxr/base/trace/trace.h>
#include <pxr/imaging/hd/collectionSchema.h>
#include <pxr/imaging/hd/collectionsSchema.h>
#include <pxr/imaging/hd/containerDataSourceEditor.h>
#include <pxr/imaging/hd/dataSourceLocator.h>
#include <pxr/imaging/hd/dataSourceTypeDefs.h>
#include <pxr/imaging/hd/filteringSceneIndex.h>
#include <pxr/imaging/hd/instancedBySchema.h>
#include <pxr/imaging/hd/instancerTopologySchema.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/sceneGlobalsSchema.h>
#include <pxr/imaging/hd/sceneIndexPrimView.h>
#include <pxr/imaging/hd/schema.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/visibilitySchema.h>
#include <pxr/imaging/hdsi/utils.h>

#include <UT/UT_String.h>
#include <UT/UT_TagManager.h>
#include <UT/UT_WorkBuffer.h>

PXR_NAMESPACE_OPEN_SCOPE

TF_DEFINE_PRIVATE_TOKENS(
    _tokens,
    (renderVisibility)
    (cameraVisibility)
    (matte)
    (prune)
    ((kmaHoldoutMode, "karma:object:holdoutmode"))
    ((kmaRenderVisibility, "karma:object:rendervisibility"))
);

/* static */
BRAY_HdRenderPassSceneIndexRefPtr
BRAY_HdRenderPassSceneIndex::New(
        const HdSceneIndexBaseRefPtr& inputSceneIndex)
{
    return TfCreateRefPtr(  
            new BRAY_HdRenderPassSceneIndex(inputSceneIndex));
}

BRAY_HdRenderPassSceneIndex::BRAY_HdRenderPassSceneIndex(
        const HdSceneIndexBaseRefPtr &inputSceneIndex)
    : HdSingleInputFilteringSceneIndexBase(inputSceneIndex)
{
}

static bool
_IsGeometryType(const TfToken &primType)
{
    // Additional gprim types supported by HdPrman, beyond those in
    // HdPrimTypeIsGprim().
    static const TfTokenVector extraGeomTypes = {
            HdPrimTypeTokens->cone,
            HdPrimTypeTokens->cylinder,
            HdPrimTypeTokens->sphere,
    };
    return HdPrimTypeIsGprim(primType) ||
           std::find(extraGeomTypes.begin(), extraGeomTypes.end(), primType)
                   != extraGeomTypes.end();
}

// Prototypes are an internal detail that user collections cannot address.
// Render pass rules reach their instances through the instancer instead.
static bool
_IsPrototype(const HdSceneIndexPrim &prim)
{
    if (HdInstancedBySchema instancedBy =
                HdInstancedBySchema::GetFromParent(prim.dataSource)) {
        // Scene indices *might* add an empty instancedBy on non-instanced prims.
        if (HdPathArrayDataSourceHandle pathsDs = instancedBy.GetPaths()) {
            return !pathsDs->GetTypedValue(0.0f).empty();
        }
    }
    return false;
}

// Returns true for instancers created for native instances, as opposed to
// authored point instancers. Only the former have instanceLocations.
static bool
_IsNativeInstancer(const HdSceneIndexPrim &prim)
{
    if (prim.primType != HdPrimTypeTokens->instancer) {
        return false;
    }
    if (auto topo = HdInstancerTopologySchema::GetFromParent(prim.dataSource)) {
        if (HdPathArrayDataSourceHandle locationsDs = topo.GetInstanceLocations()) {
            return !locationsDs->GetTypedValue(0.0f).empty();
        }
    }
    return false;
}

// Returns true if the renderVisibility rules apply to this prim.
static bool
_ShouldApplyPassVisibility(const HdSceneIndexPrim &prim)
{
    if (prim.primType == HdPrimTypeTokens->instancer) {
        // Native instancers are a Hydra construct and should never be matched.
        // Their instances are matched through instanceLocations instead.
        return !_IsNativeInstancer(prim);
    }
    return _IsGeometryType(prim.primType) ||
           HdPrimTypeIsLight(prim.primType) ||
           prim.primType == HdPrimTypeTokens->lightFilter;
}

// Returns true if the matte rules apply to this prim.
static bool
_ShouldApplyPassMatte(const HdSceneIndexPrim &prim)
{
    if (prim.primType == HdPrimTypeTokens->instancer) {
        // Native instancers are a Hydra construct and should never be matched.
        // Their instances are matched through instanceLocations instead.
        return !_IsNativeInstancer(prim);
    }
    return _IsGeometryType(prim.primType);
}

static bool
_IsVisible(const HdContainerDataSourceHandle& primSource)
{
    if (const auto visSchema = HdVisibilitySchema::GetFromParent(primSource)) {
        if (const HdBoolDataSourceHandle visDs = visSchema.GetVisibility()) {
            return visDs->GetTypedValue(0.0f);
        }
    }
    return true;
}

static VtValue
_GetPrimvarValue(const HdSceneIndexPrim &prim, const TfToken &name)
{
    if (const HdPrimvarsSchema primvarsSchema =
                HdPrimvarsSchema::GetFromParent(prim.dataSource)) {
        if (HdPrimvarSchema primvarSchema = primvarsSchema.GetPrimvar(name)) {
            if (const auto valueDs = primvarSchema.GetPrimvarValue()) {
                return valueDs->GetValue(0);
            }
        }
    }
    return VtValue();
}

// Returns the per-instance values of a primvar, or an array of the default
// value if there aren't any.
template <typename T>
static VtArray<T>
_GetInstanceValues(
        const HdSceneIndexPrim &prim,
        const TfToken &name,
        size_t size,
        const T &defaultValue)
{
    const VtValue value = _GetPrimvarValue(prim, name);
    if (value.IsHolding<VtArray<T>>() && value.GetArraySize() == size) {
        return value.UncheckedGet<VtArray<T>>();
    }
    return VtArray<T>(size, defaultValue);
}

// Removes primary rays from a karma:object:rendervisibility expression.
static std::string
_HideFromCamera(const std::string &visibility)
{
    UT_TagManager mgr;
    UT_String errors;
    UT_WorkBuffer result;
    mgr.editExpression(
            mgr.createExpression(visibility.c_str(), errors),
            "primary", UT_TagManager::TAG_OP_RM, errors)
        ->getExpressionString(result);
    return result.toStdString();
}

template <typename T>
static HdContainerDataSourceHandle
_BuildInstancePrimvar(const VtArray<T> &values)
{
    return HdPrimvarSchema::Builder()
            .SetPrimvarValue(
                HdRetainedTypedSampledDataSource<VtArray<T>>::New(values))
            .SetInterpolation(HdPrimvarSchema::BuildInterpolationDataSource(
                HdPrimvarSchemaTokens->instance))
            .Build();
}

bool
BRAY_HdRenderPassSceneIndex::_RenderPassState::DoesOverrideMatte(
        SdfPath const& primPath,
        HdSceneIndexPrim const& prim) const
{
    return matteEval
           && _ShouldApplyPassMatte(prim)
           && matteEval->Match(primPath);
}

bool
BRAY_HdRenderPassSceneIndex::_RenderPassState::DoesOverrideVis(
        SdfPath const& primPath,
        HdSceneIndexPrim const& prim) const
{
    return renderVisEval
           && _ShouldApplyPassVisibility(prim)
           && !renderVisEval->Match(primPath)
           && _IsVisible(prim.dataSource);
}

bool
BRAY_HdRenderPassSceneIndex::_RenderPassState::DoesOverrideCameraVis(
        SdfPath const& primPath,
        HdSceneIndexPrim const& prim) const
{
    return cameraVisEval
           && _ShouldApplyPassVisibility(prim)
           && !cameraVisEval->Match(primPath);
}

bool
BRAY_HdRenderPassSceneIndex::_RenderPassState::DoesPrune(
        SdfPath const& primPath) const
{
    return pruneEval && pruneEval->Match(primPath);
}

HdSceneIndexPrim 
BRAY_HdRenderPassSceneIndex::GetPrim(
        const SdfPath &primPath) const
{
    // Pruning
    //
    // Note that we also apply pruning in GetChildPrimPaths(), but
    // this ensures that even if a downstream scene index asks
    // for a pruned path, it will remain pruned.
    if (_activeRenderPass.DoesPrune(primPath)) {
        return HdSceneIndexPrim();
    }

    HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(primPath);
    // Prototypes are shared by all their instances, so the pass is applied
    // (per instance) on the instancer instead.
    if (_IsPrototype(prim)) {
        return prim;
    }

    // Temp storage for overriding primvars.
    TfSmallVector<TfToken, 2> primvarNames;
    TfSmallVector<HdDataSourceBaseHandle, 2> primvarVals;

    // Render Visibility -> HdVisibilitySchema
    //
    // Renderable prims that are visible in the upstream scene index,
    // but excluded from the pass renderVisibility collection, get their
    // visibility overriden to 0.
    //
    if (_activeRenderPass.DoesOverrideVis(primPath, prim)) {
        static const HdContainerDataSourceHandle invisDs =
                HdRetainedContainerDataSource::New(
                    HdVisibilitySchema::GetSchemaToken(),
                    HdVisibilitySchema::Builder()
                        .SetVisibility(
                            HdRetainedTypedSampledDataSource<bool>::New(0))
                        .Build());
        prim.dataSource =
                HdOverlayContainerDataSource::New(invisDs, prim.dataSource);
    }

    // Camera Visibility -> karma:object:rendervisibility
    //
    // Renderable prims that are excluded from the pass cameraVisibility
    // collection get primary rays removed from their
    // karma:object:rendervisibility primvar.
    //
    if (_activeRenderPass.DoesOverrideCameraVis(primPath, prim)) {
        const VtValue value =
                _GetPrimvarValue(prim, _tokens->kmaRenderVisibility);
        const HdContainerDataSourceHandle cameraInvisDs =
                HdPrimvarSchema::Builder()
                    .SetPrimvarValue(
                        HdRetainedTypedSampledDataSource<std::string>::New(
                            _HideFromCamera(
                                value.GetWithDefault<std::string>("*"))))
                    .SetInterpolation(
                        HdPrimvarSchema::BuildInterpolationDataSource(
                            HdPrimvarSchemaTokens->constant))
                    .Build();
        primvarNames.push_back(_tokens->kmaRenderVisibility);
        primvarVals.push_back(cameraInvisDs);
    }

    // Matte -> karma:object:holdoutmode
    //
    // If the matte pattern matches this prim, set karma:object:holdoutmode=1.
    // Matte only applies to geometry types and point instancers.
    // We do not bother to check if the upstream prim already
    // has matte set since that is essentially never the case.
    //
    if (_activeRenderPass.DoesOverrideMatte(primPath, prim)) {
        static const HdContainerDataSourceHandle matteDs =
                HdPrimvarSchema::Builder()
                    .SetPrimvarValue(
                        HdRetainedTypedSampledDataSource<int>::New(1))
                    .SetInterpolation(HdPrimvarSchema::BuildInterpolationDataSource(
                        HdPrimvarSchemaTokens->constant))
                    .Build();
        primvarNames.push_back(_tokens->kmaHoldoutMode);
        primvarVals.push_back(matteDs);
    }

    // Native instances are matched individually. The pass can only hide or
    // matte them further, so start from the instancer's existing state and
    // leave it alone unless something changes.
    if (_IsNativeInstancer(prim)) {
        const _RenderPassState &pass = _activeRenderPass;
        const HdInstancerTopologySchema topo =
                HdInstancerTopologySchema::GetFromParent(prim.dataSource);
        const VtArray<SdfPath> locations =
                topo.GetInstanceLocations()->GetTypedValue(0);
        const size_t numInstances = locations.size();

        VtBoolArray mask;
        if (HdBoolArrayDataSourceHandle maskDs = topo.GetMask()) {
            mask = maskDs->GetTypedValue(0);
        }
        if (mask.size() != numInstances) {
            mask.assign(numInstances, true);
        }
        VtStringArray renderVis = _GetInstanceValues<std::string>(
                prim, _tokens->kmaRenderVisibility, numInstances, "*");
        VtIntArray holdoutMode = _GetInstanceValues<int>(
                prim, _tokens->kmaHoldoutMode, numInstances, 0);

        bool maskChanged = false;
        bool renderVisChanged = false;
        bool holdoutModeChanged = false;
        for (size_t i = 0; i < numInstances; ++i) {
            const SdfPath &path = locations[i];
            if (mask[i] && (pass.DoesPrune(path)
                            || (pass.renderVisEval
                                && !pass.renderVisEval->Match(path)))) {
                mask[i] = false;
                maskChanged = true;
            }
            if (pass.cameraVisEval && !pass.cameraVisEval->Match(path)) {
                renderVis[i] = _HideFromCamera(renderVis[i]);
                renderVisChanged = true;
            }
            if (!holdoutMode[i]
                && pass.matteEval && pass.matteEval->Match(path)) {
                holdoutMode[i] = 1;
                holdoutModeChanged = true;
            }
        }

        if (maskChanged) {
            prim.dataSource = HdOverlayContainerDataSource::New(
                    HdRetainedContainerDataSource::New(
                        HdInstancerTopologySchema::GetSchemaToken(),
                        HdInstancerTopologySchema::Builder()
                            .SetMask(
                                HdRetainedTypedSampledDataSource<VtBoolArray>::New(mask))
                            .Build()),
                    prim.dataSource);
        }
        if (renderVisChanged) {
            primvarNames.push_back(_tokens->kmaRenderVisibility);
            primvarVals.push_back(_BuildInstancePrimvar(renderVis));
        }
        if (holdoutModeChanged) {
            primvarNames.push_back(_tokens->kmaHoldoutMode);
            primvarVals.push_back(_BuildInstancePrimvar(holdoutMode));
        }
    }

    // Apply any accumulated primvar overrides.
    if (!primvarNames.empty()) {
        prim.dataSource =
                HdOverlayContainerDataSource::New(
                    HdRetainedContainerDataSource::New(
                        HdPrimvarsSchema::GetSchemaToken(),
                        HdPrimvarsSchema::BuildRetained(
                            primvarNames.size(),
                            primvarNames.data(),
                            primvarVals.data())),
                    prim.dataSource);
    }

    return prim;
}

SdfPathVector 
BRAY_HdRenderPassSceneIndex::GetChildPrimPaths(
        const SdfPath &primPath) const
{
    if (_activeRenderPass.pruneEval) {
        SdfPathVector childPathVec =
                _GetInputSceneIndex()->GetChildPrimPaths(primPath);
        HdsiUtilsRemovePrunedChildren(primPath, *_activeRenderPass.pruneEval,
                                      &childPathVec);
        return childPathVec;
    } else {
        return _GetInputSceneIndex()->GetChildPrimPaths(primPath);
    }
}

/*

General notes on change processing and invalidation:

- Rather than lazily evaluate the active render pass state,
  and be prepared to do so from multiple caller threads, we
  instead greedily set up the active render pass state.
  Though greedy, this is a small amount of computation,
  and only triggered on changes to two specific scene locations:
  the root scope where HdSceneGlobalsSchema lives, and the
  scope where the designated active render pass lives.

- The list of entries for prims added, dirtied, or removed
  must be filtered against the active render pass prune collection.

- The list of entries for prims added, dirtied, or removed
  can imply changes to which render pass is active, or to the
  contents of the active render pass.  In either case, if the
  effective render pass state changes, downstream observers
  must be notified about the effects.

*/

// Helper to scan an entry vector for an entry that
// could affect the active render pass.
template <typename ENTRIES>
inline static bool
_EntryCouldAffectPass(
        const ENTRIES &entries,
        SdfPath const& activeRenderPassPath)
{
    for (const auto& entry: entries) {
        // The prim at the root path contains the HdSceneGlobalsSchema.
        // The prim at the render pass path controls its behavior.
        if (entry.primPath.IsAbsoluteRootPath()
            || entry.primPath == activeRenderPassPath) {
            return true;
        }
    }
    return false;
}

// Helper to apply pruning to an entry list.
// Returns true if any pruning was applied, putting surviving entries
// into *postPruneEntries.
template <typename ENTRIES>
inline static bool
_PruneEntries(
        std::optional<HdCollectionExpressionEvaluator> &pruneEval,
        const ENTRIES &entries, ENTRIES *postPruneEntries)
{
    if (!pruneEval) {
        // No pruning active.
        return false;
    }
    // Pre-pass to see if any prune applies to the list.
    bool foundEntryToPrune = false;
    for (const auto& entry: entries) {
        if (pruneEval->Match(entry.primPath)) {
            foundEntryToPrune = true;
            break;
        }
    }
    if (!foundEntryToPrune) {
        // No entries to prune.
        return false;
    } else {
        // Prune matching entries.
        for (const auto& entry: entries) {
            if (!pruneEval->Match(entry.primPath)) {
                // Accumulate survivors.
                postPruneEntries->push_back(entry);
            }
        }
        return true;
    }
}

void
BRAY_HdRenderPassSceneIndex::_PrimsAdded(
        const HdSceneIndexBase &sender,
        const HdSceneIndexObserver::AddedPrimEntries &entries)
{    
    HdSceneIndexObserver::AddedPrimEntries extraAddedEntries;
    HdSceneIndexObserver::DirtiedPrimEntries extraDirtyEntries;
    HdSceneIndexObserver::RemovedPrimEntries extraRemovedEntries;

    // Check if any entry could affect the active render pass.
    if (_EntryCouldAffectPass(entries, _activeRenderPass.renderPassPath)) {
        _UpdateActiveRenderPassState(
                &extraAddedEntries, &extraDirtyEntries, &extraRemovedEntries);
    }

    // Filter entries against any active render pass prune collection.
    if (!_PruneEntries(_activeRenderPass.pruneEval, entries,
                       &extraAddedEntries)) {
        _SendPrimsAdded(entries);
    }

    _SendPrimsAdded(extraAddedEntries);
    _SendPrimsRemoved(extraRemovedEntries);
    _SendPrimsDirtied(extraDirtyEntries);
}

void 
BRAY_HdRenderPassSceneIndex::_PrimsRemoved(
        const HdSceneIndexBase &sender,
        const HdSceneIndexObserver::RemovedPrimEntries &entries)
{
    HdSceneIndexObserver::AddedPrimEntries extraAddedEntries;
    HdSceneIndexObserver::DirtiedPrimEntries extraDirtyEntries;
    HdSceneIndexObserver::RemovedPrimEntries extraRemovedEntries;

    // Check if any entry could affect the active render pass.
    if (_EntryCouldAffectPass(entries, _activeRenderPass.renderPassPath)) {
        _UpdateActiveRenderPassState(
                &extraAddedEntries, &extraDirtyEntries, &extraRemovedEntries);
    }

    // Filter entries against any active render pass prune collection.
    if (!_PruneEntries(_activeRenderPass.pruneEval, entries,
                       &extraRemovedEntries)) {
        _SendPrimsRemoved(entries);
    }

    _SendPrimsAdded(extraAddedEntries);
    _SendPrimsRemoved(extraRemovedEntries);
    _SendPrimsDirtied(extraDirtyEntries);
}

void
BRAY_HdRenderPassSceneIndex::_PrimsDirtied(
        const HdSceneIndexBase &sender,
        const HdSceneIndexObserver::DirtiedPrimEntries &entries)
{
    HdSceneIndexObserver::AddedPrimEntries extraAddedEntries;
    HdSceneIndexObserver::DirtiedPrimEntries extraDirtyEntries;
    HdSceneIndexObserver::RemovedPrimEntries extraRemovedEntries;

    // Check if any entry could affect the active render pass.
    if (_EntryCouldAffectPass(entries, _activeRenderPass.renderPassPath)) {
        _UpdateActiveRenderPassState(
                &extraAddedEntries, &extraDirtyEntries, &extraRemovedEntries);
    }

    // Filter entries against any active render pass prune collection.
    if (!_PruneEntries(_activeRenderPass.pruneEval, entries,
                       &extraDirtyEntries)) {
        _SendPrimsDirtied(entries);
    }

    _SendPrimsAdded(extraAddedEntries);
    _SendPrimsRemoved(extraRemovedEntries);
    _SendPrimsDirtied(extraDirtyEntries);
}

// Helper method to compile a collection evaluator.
static void
_CompileCollection(
        HdCollectionsSchema const& collections,
        TfToken const& collectionName,
        HdSceneIndexBaseRefPtr const& sceneIndex,
        SdfPathExpression *expr,
        std::optional<HdCollectionExpressionEvaluator> *eval)
{
    if (HdCollectionSchema collection =
                collections.GetCollection(collectionName)) {
        if (HdPathExpressionDataSourceHandle pathExprDs =
                    collection.GetMembershipExpression()) {
            *expr = pathExprDs->GetTypedValue(0.0);
            // An authored-but-empty membership expression denotes a
            // collection that matches *nothing*, which is still valid,
            // so _always_ generate an evaluator.
            // (the original USD code made this conditional on !IsEmpty())
            *eval = HdCollectionExpressionEvaluator(sceneIndex, *expr);
        }
    }
}

void
BRAY_HdRenderPassSceneIndex::_UpdateActiveRenderPassState(
        HdSceneIndexObserver::AddedPrimEntries *addedEntries,
        HdSceneIndexObserver::DirtiedPrimEntries *dirtyEntries,
        HdSceneIndexObserver::RemovedPrimEntries *removedEntries)
{
    TRACE_FUNCTION();

    // Swap out the prior pass state to compare against.
    _RenderPassState &state = _activeRenderPass;
    _RenderPassState priorState;
    std::swap(state, priorState);

    // Check upstream scene index for an active render pass.
    HdSceneIndexBaseRefPtr inputSceneIndex = _GetInputSceneIndex();
    HdSceneGlobalsSchema globals =
            HdSceneGlobalsSchema::GetFromSceneIndex(inputSceneIndex);
    if (HdPathDataSourceHandle pathDs = globals.GetActiveRenderPassPrim()) {
        state.renderPassPath = pathDs->GetTypedValue(0.0);
    }
    if (state.renderPassPath.IsEmpty() && priorState.renderPassPath.IsEmpty()) {
        // Avoid further work if no render pass was or is active.
        return;
    }
    if (!state.renderPassPath.IsEmpty()) {
        const HdSceneIndexPrim passPrim =
                inputSceneIndex->GetPrim(state.renderPassPath);
        if (HdCollectionsSchema collections =
                    HdCollectionsSchema::GetFromParent(passPrim.dataSource)) {
            // Prepare evaluators for render pass collections.
            _CompileCollection(collections, _tokens->matte,
                               inputSceneIndex,
                               &state.matteExpr,
                               &state.matteEval);
            _CompileCollection(collections, _tokens->renderVisibility,
                               inputSceneIndex,
                               &state.renderVisExpr,
                               &state.renderVisEval);
            _CompileCollection(collections, _tokens->cameraVisibility,
                               inputSceneIndex,
                               &state.cameraVisExpr,
                               &state.cameraVisEval);
            _CompileCollection(collections, _tokens->prune,
                               inputSceneIndex,
                               &state.pruneExpr,
                               &state.pruneEval);
        }
    }

    // Short-circuit the analysis below based on which patterns changed.
    const bool visOrMatteExprDidChange =
            state.matteExpr != priorState.matteExpr ||
            state.renderVisExpr != priorState.renderVisExpr ||
            state.cameraVisExpr != priorState.cameraVisExpr;

    if (state.pruneExpr == priorState.pruneExpr && !visOrMatteExprDidChange) {
        // No patterns changed; nothing to invalidate.
        return;
    }

    // Generate change entries for affected prims.
    // Consider all upstream prims.
    //
    // TODO: HdCollectionExpressionEvaluator::PopulateAllMatches()
    // should be used here instead, since in the future it will handle
    // instance matches as well as parallel traversal.
    //
    for (const SdfPath &path: HdSceneIndexPrimView(_GetInputSceneIndex())) {
        const HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(path);
        if (priorState.DoesPrune(path)) {
            // The prim had been pruned.
            if (!state.DoesPrune(path)) {
                // The prim is no longer pruned, so add it back.
                addedEntries->push_back({path, prim.primType});
            } else {
                // The prim is still pruned, so nothing to do.
            }
        } else if (state.DoesPrune(path)) {
            // The prim is newly pruned, so remove it.
            removedEntries->push_back({path});
        } else if (visOrMatteExprDidChange && !_IsPrototype(prim)) {
            // Determine which (if any) locators on the upstream prim
            // are dirtied by the change in render pass state.
            const bool visibilityDidChange =
                    (priorState.DoesOverrideVis(path, prim)
                     != state.DoesOverrideVis(path, prim));
            const bool primvarsDidChange =
                    (priorState.DoesOverrideCameraVis(path, prim)
                     != state.DoesOverrideCameraVis(path, prim)) ||
                    (priorState.DoesOverrideMatte(path, prim)
                     != state.DoesOverrideMatte(path, prim));
            if (primvarsDidChange || visibilityDidChange) {
                HdDataSourceLocatorSet locators;
                if (primvarsDidChange) {
                    locators.insert(HdPrimvarsSchema::GetDefaultLocator());
                }
                if (visibilityDidChange) {
                    locators.insert(HdVisibilitySchema::GetDefaultLocator());
                }
                dirtyEntries->push_back({path, locators});
            }
        }
        // We need to handle instancers as a special follow-up case, as the
        // render pass rules may have initially been targeting native instances
        // (which have since turned into instancers in Hydra).
        if (prim.primType == HdPrimTypeTokens->instancer)
        {
            // TODO: Ideally we'd do a very granular and detailed analysis as to
            //       whether any of the render pass changes mean changes for any
            //       of the individual instances. But, for, now just assume if
            //       anything about the render pass changes then the instancer's
            //       primvars and topology should be considered dirty.
            HdDataSourceLocatorSet locators {
                HdPrimvarsSchema::GetDefaultLocator(),
                HdInstancerTopologySchema::GetDefaultLocator()
            };
            dirtyEntries->push_back({path, locators});
        }
    }
}

PXR_NAMESPACE_CLOSE_SCOPE
