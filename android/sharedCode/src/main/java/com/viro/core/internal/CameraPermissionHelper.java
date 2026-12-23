//
//  Copyright (c) 2017-present, ViroMedia, Inc.
//  All rights reserved.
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

package com.viro.core.internal;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.pm.PackageManager;
import androidx.activity.result.ActivityResultCallback;
import androidx.activity.result.ActivityResultLauncher;
import androidx.activity.result.ActivityResultRegistry;
import androidx.activity.result.ActivityResultRegistryOwner;
import androidx.activity.result.contract.ActivityResultContracts;
import androidx.core.app.ActivityCompat;
import androidx.core.content.ContextCompat;

import java.util.Map;
import java.util.UUID;

/**
 * Helper to ask camera permission.
 * @hide
 */
public class CameraPermissionHelper {
  private static final String CAMERA_PERMISSION = Manifest.permission.CAMERA;
  private static final int CAMERA_PERMISSION_CODE = 0;

  /**
   * Check to see we have the necessary permissions for this app.
   */
  public static boolean hasCameraPermission(Context context) {
    return ContextCompat.checkSelfPermission(context, CAMERA_PERMISSION) ==
            PackageManager.PERMISSION_GRANTED;
  }

  /**
   * Hears how a camera request ended, possibly before {@link #requestCameraPermission} returns.
   */
  public interface RequestListener {
    /** The camera was allowed or refused, by the user or by Android without asking them. */
    void onAnswered();

    /** Android dropped the request because another permission request was in progress. */
    void onCancelled();
  }

  /**
   * Ask for the camera. The listener is only called when the activity is an androidx
   * ComponentActivity: a plain Activity hands the answer to nobody but itself.
   */
  public static void requestCameraPermission(Activity activity, RequestListener listener) {
    try {
      if (RegistryRequest.launch(activity, listener)) {
        return;
      }
    } catch (NoClassDefFoundError e) {
      // The app has no androidx.activity, or one older than 1.2.
    }
    ActivityCompat.requestPermissions(activity, new String[]{CAMERA_PERMISSION},
            CAMERA_PERMISSION_CODE);
  }

  // Apart, so that the androidx.activity classes are only looked up inside the try above.
  private static class RegistryRequest implements ActivityResultCallback<Map<String, Boolean>> {
    private final RequestListener mListener;
    private final ActivityResultLauncher<String[]> mLauncher;

    private RegistryRequest(ActivityResultRegistry registry, RequestListener listener) {
      mListener = listener;
      // A key used twice would hand a late answer to the next request.
      mLauncher = registry.register("viro_camera_" + UUID.randomUUID(),
              new ActivityResultContracts.RequestMultiplePermissions(), this);
    }

    static boolean launch(Activity activity, RequestListener listener) {
      if (!(activity instanceof ActivityResultRegistryOwner)) {
        return false;
      }
      ActivityResultRegistry registry =
              ((ActivityResultRegistryOwner) activity).getActivityResultRegistry();
      new RegistryRequest(registry, listener).mLauncher.launch(new String[]{CAMERA_PERMISSION});
      return true;
    }

    @Override
    public void onActivityResult(Map<String, Boolean> answers) {
      mLauncher.unregister();
      if (answers.isEmpty()) {
        mListener.onCancelled();
      } else {
        mListener.onAnswered();
      }
    }
  }

  /**
   * Given a set of permissions and results from {@link Activity#onRequestPermissionsResult(int, String[], int[])},
   * we check to see if the requested Camera permission had been granted or not.
   */
  public static boolean checkResult(int req, String[] perm, int[] result, Context context){
    if (req != CAMERA_PERMISSION_CODE) {
      return false;
    }

    for (int i = 0; i < perm.length; i ++){
      if (perm[i].equals(Manifest.permission.CAMERA) &&
              result[i] == PackageManager.PERMISSION_GRANTED) {
          return true;
        }
      }

    return false;
  }
}
