/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/field.h"
#include "hydra/util.h"

#include "util/log.h"

#ifdef WITH_OPENVDB
#  include "hydra/session.h"
#  include "scene/image_vdb.h"
#  include "scene/scene.h"

#  include <filesystem>
#  include <system_error>
#endif

#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/volumeFieldSchema.h>
#include <pxr/usd/sdf/assetPath.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

#ifdef WITH_OPENVDB
class HdCyclesVolumeLoader : public VDBImageLoader {
 public:
  HdCyclesVolumeLoader(HdCyclesSession *session,
                       const SdfPath &field,
                       const uint64_t load,
                       const std::string &filePath,
                       const std::string &gridName)
      : VDBImageLoader(gridName), _session(session), _field(field), _load(load)
  {
    /* Disable delay loading and file copying, this has poor performance on network drives. */
    const bool delay_load = false;
    try {
      /* Blender initialises OpenVDB itself, so nothing in Cycles does. Without it no grid type
       * is registered and readGrid throws. The call is idempotent and thread-safe. */
      openvdb::initialize();
      std::error_code existsError;
      const bool exists = std::filesystem::exists(filePath, existsError);
      if (existsError) {
        _failure = "could not tell whether " + filePath + " exists: " + existsError.message();
        LOG_ERROR << "Error loading OpenVDB file: " << _failure;
        return;
      }
      if (!exists) {
        _absence = "there is no file " + filePath;
        return;
      }
      if (session->TestFieldLoadFails(gridName)) {
        _failure = "test hook failure";
        LOG_ERROR << "Error loading OpenVDB file: " << _failure;
        return;
      }
      openvdb::io::File file(filePath);
#  ifdef OPENVDB_USE_DELAYED_LOADING
      file.setCopyMaxBytes(0);
#  endif
      if (file.open(delay_load)) {
        if (!file.hasGrid(gridName)) {
          _absence = filePath + " has no grid " + gridName;
          return;
        }
        grid = file.readGrid(gridName);
      }
      if (!grid) {
        _failure = "the file did not open";
      }
    }
    catch (const std::exception &e) {
      _failure = e.what();
      LOG_ERROR << "Error loading OpenVDB file: " << e.what();
    }
    catch (...) {
      _failure = "Unknown error";
      LOG_ERROR << "Error loading OpenVDB file: Unknown error";
    }
  }

  /* Runs on the session thread as the image manager loads the image, the first moment the grid is
   * known to render or not. */
  bool load_metadata(ImageMetaData &metadata,
                     const ImageLoaderParams &params,
                     Progress &progress) override
  {
    const bool loaded = VDBImageLoader::load_metadata(metadata, params, progress);
    std::string failure = _failure;
    if (!loaded && failure.empty() && _absence.empty()) {
      failure = "Cycles could not prepare the grid for rendering";
    }
    _session->EndFieldLoad(_field, _load, failure, _absence);
    return loaded;
  }

 private:
  HdCyclesSession *_session;
  SdfPath _field;
  uint64_t _load;
  std::string _failure;
  std::string _absence;
};
#endif

HdCyclesField::HdCyclesField(const SdfPath &bprimId, const TfToken & /*typeId*/) : HdField(bprimId)
{
}

HdCyclesField::~HdCyclesField() = default;

HdDirtyBits HdCyclesField::GetInitialDirtyBitsMask() const
{
  return DirtyBits::DirtyParams;
}

void HdCyclesField::Sync(HdSceneDelegate *sceneDelegate,
                         HdRenderParam *renderParam,
                         HdDirtyBits *dirtyBits)
{
#ifdef WITH_OPENVDB
  const SdfPath &id = GetId();

  if (*dirtyBits & DirtyBits::DirtyParams) {
    const HdSceneIndexPrim prim = GetPrim(sceneDelegate, id);
    HdVolumeFieldSchema schema = HdVolumeFieldSchema::GetFromParent(prim.dataSource);

    SdfAssetPath assetPath;
    if (auto ds = schema.GetFilePath()) {
      assetPath = ds->GetTypedValue(0.0f);
    }

    std::string filename = assetPath.GetResolvedPath();
    if (filename.empty()) {
      filename = assetPath.GetAssetPath();
    }

    TfToken fieldName;
    if (auto ds = schema.GetFieldName()) {
      fieldName = ds->GetTypedValue(0.0f);
    }

    auto *const session = static_cast<HdCyclesSession *>(renderParam);
    {
      const SceneLock lock(renderParam);

      if (!filename.empty() && !fieldName.IsEmpty()) {
        const uint64_t load = session->BeginFieldLoad(id);
        unique_ptr<ImageLoader> loader = make_unique<HdCyclesVolumeLoader>(
            session, id, load, filename, fieldName.GetString());

        ImageParams params;
        params.frame = 0.0f;

        _handle = lock.scene->image_manager->add_image(std::move(loader), params, false);
      }
      else {
        session->ForgetField(id);
        _handle.clear();
      }
    }
  }
#else
  (void)sceneDelegate;
  (void)renderParam;
#endif

  *dirtyBits = DirtyBits::Clean;
}

void HdCyclesField::Finalize(HdRenderParam *renderParam)
{
#ifdef WITH_OPENVDB
  static_cast<HdCyclesSession *>(renderParam)->ForgetField(GetId());
#endif
  HdField::Finalize(renderParam);
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
