//
//  VROSoundDataGVR.cpp
//  ViroRenderer
//
//  Created by Andy Chu on 1/30/17.
//  Copyright © 2017 Viro Media. All rights reserved.
//
//  Permission is hereby granted, free of charge, to any person obtaining
//  a copy of this software and associated documentation files (the
//  "Software"), to deal in the Software without restriction, including
//  without limitation the rights to use, copy, modify, merge, publish,
//  distribute, sublicense, and/or sell copies of the Software, and to
//  permit persons to whom the Software is furnished to do so, subject to
//  the following conditions:
//
//  The above copyright notice and this permission notice shall be included
//  in all copies or substantial portions of the Software.
//
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
//  EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
//  MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
//  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
//  CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
//  TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
//  SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

#include "VROSoundDataGVR.h"
#include "VROPlatformUtil.h"
#include "VROStringUtil.h"
#include <mutex>
#include <map>
#include "VROLog.h"

std::shared_ptr<VROSoundDataGVR> VROSoundDataGVR::create(std::string resource, VROResourceType type) {
    std::shared_ptr<VROSoundDataGVR> data = std::make_shared<VROSoundDataGVR>(resource, type);
    data->setup(resource, type);
    return data;
}

VROSoundDataGVR::VROSoundDataGVR(std::string resource, VROResourceType type) :
    _resource(resource),
    _resourceType(type),
    _status(VROSoundDataStatus::NotLoaded),
    _deleteFileOnDestroy(false) {
    
}

VROSoundDataGVR::~VROSoundDataGVR() {
    if (_deleteFileOnDestroy) {
        VROPlatformDeleteFile(_localPath);
    }
}

// The bundled resources copied to local files so far, by resource. Copying one means
// reading it out of the application package and writing it to the cache directory,
// and every load of a sound used to do that again, to the same file, on whichever
// thread asked: for a sound mounted for each cue that was the application's main
// thread, once a cue.
static std::mutex sBundledCopiesMutex;
static std::map<std::string, std::string> sBundledCopies;

std::string VROSoundDataGVR::copyBundledResourceOnce(const std::string &resource) {
    // Held across the copy, so two loads of one resource make one copy.
    std::lock_guard<std::mutex> lock(sBundledCopiesMutex);
    auto it = sBundledCopies.find(resource);
    if (it != sBundledCopies.end()) {
        return it->second;
    }
    bool isTemp = false;
    std::string path = VROPlatformCopyResourceToFile(resource, &isTemp);
    if (!path.empty()) {
        sBundledCopies[resource] = path;
    }
    return path;
}

void VROSoundDataGVR::setup(std::string resource, VROResourceType resourceType) {
    if (_status == VROSoundDataStatus::NotLoaded) {
        std::weak_ptr<VROSoundDataGVR> weakPtr = shared_from_this();

        // A resource bundled with the application: copied once per process, and off
        // the calling thread. The copy is shared, so it is not deleted with this data.
        bool bundled = resourceType == VROResourceType::BundledResource ||
                       (resourceType == VROResourceType::URL && VROStringUtil::startsWith(resource, "res:"));
        if (bundled) {
            VROPlatformDispatchAsyncBackground([weakPtr, resource] {
                std::string path = copyBundledResourceOnce(resource);
                std::shared_ptr<VROSoundDataGVR> data = weakPtr.lock();
                if (!data) {
                    return;
                }
                if (path.empty()) {
                    pinfo("Failed to load sound resource [%s]", resource.c_str());
                    data->error("Failed to load sound");
                } else {
                    data->ready(path, false);
                }
            });
            return;
        }

        std::function<void(std::string, bool)> onFinish = [weakPtr](std::string fileName, bool isTemp) {
            std::shared_ptr<VROSoundDataGVR> data = weakPtr.lock();
            if (data) {
                data->ready(fileName, isTemp);
            }
        };
 
        std::function<void(std::string)> onError = [weakPtr](std::string error) {
            std::shared_ptr<VROSoundDataGVR> data = weakPtr.lock();
            if (data) {
                data->error(error);
            }
        };
        VROModelIOUtil::retrieveResourceAsync(resource, resourceType, onFinish,
               [resource, onError]() {
                   // Error callback
                   pinfo("Failed to load sound resource [%s]", resource.c_str());
                   onError("Failed to load sound");
        });
    }
}

void VROSoundDataGVR::ready(std::string fileName, bool isTemp) {
    {
        std::lock_guard<std::mutex> lock(_statusMutex);
        _status = VROSoundDataStatus::Ready;
        _error.clear();
        _localPath = fileName;
        _deleteFileOnDestroy = isTemp;
    }
    notifyDelegateOfStatus();
}

void VROSoundDataGVR::error(std::string err) {
    {
        std::lock_guard<std::mutex> lock(_statusMutex);
        _status = VROSoundDataStatus::Error;
        _error = err;
    }
    notifyDelegateOfStatus();
}

std::string VROSoundDataGVR::getLocalFilePath() {
    std::lock_guard<std::mutex> lock(_statusMutex);
    return _localPath;
}

void VROSoundDataGVR::setDelegate(std::weak_ptr<VROSoundDataDelegate> delegate) {
    {
        std::lock_guard<std::mutex> lock(_statusMutex);
        _delegate = delegate;
    }
    notifyDelegateOfStatus();
}

void VROSoundDataGVR::notifyDelegateOfStatus() {
    std::shared_ptr<VROSoundDataDelegate> strongDelegate;
    VROSoundDataStatus status;
    std::string error;
    {
        // A load that finishes as the delegate is being set would otherwise tell it
        // twice, once from each thread: each delegate hears each status once.
        std::lock_guard<std::mutex> lock(_statusMutex);
        strongDelegate = _delegate.lock();
        status = _status;
        error = _error;
        if (!strongDelegate || status == VROSoundDataStatus::NotLoaded) {
            return;
        }
        if (_notifiedStatus == status && _notifiedDelegate.lock() == strongDelegate) {
            return;
        }
        _notifiedStatus = status;
        _notifiedDelegate = strongDelegate;
    }
    // Outside the lock: the delegate may call back into this object.
    if (status == VROSoundDataStatus::Ready) {
        strongDelegate->dataIsReady();
    }
    else if (status == VROSoundDataStatus::Error) {
        strongDelegate->dataError(error);
    }
}
