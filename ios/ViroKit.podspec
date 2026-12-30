Pod::Spec.new do |s|
  s.name                = 'ViroKit'
  s.version             = '3.6.0-moyo.0'
  s.summary             = 'Framework containing the ViroRenderer'
  s.description         = <<-DESC
    ViroKit is the core rendering framework for ViroReact.

    ARCore SDK Integration (Optional):
    ViroKit is built with weak linking for ARCore frameworks, making them optional.
    To enable Cloud Anchors, Geospatial, or Scene Semantics features:

    1. Add ARCore pods to your Podfile:
       pod 'ARCore/CloudAnchors', '~> 1.51.0'  # For Cloud Anchors
       pod 'ARCore/Geospatial', '~> 1.51.0'    # For Geospatial API
       pod 'ARCore/Semantics', '~> 1.51.0'     # For Scene Semantics

    2. Add the ViroKit weak linking post_install hook to your Podfile.
       See: https://github.com/ReactVision/viro#arcore-setup

    Without these pods, ViroKit works normally but ARCore features return
    isAvailable = false at runtime.
  DESC
  s.source              = { :path => '.' } # source is required, but path will be defined in user's Podfile (this value will be ignored).
  # Device (ios-arm64) and simulator (ios-arm64-simulator) slices.
  s.vendored_frameworks = 'ViroKit.xcframework'
  # The simulator slice is arm64 only, and CocoaPods picks an xcframework slice only when it has
  # every arch the build asks for, so a Release simulator build (arm64 and x86_64) would find none.
  # Xcode 27 runs only on Apple silicon and its simulator runtime has no x86_64, so leave it out.
  # The app target needs the same exclusion. It is not set here: CocoaPods drops a
  # user_target_xcconfig key that two pods set to different values (TensorFlowLiteC excludes i386),
  # so viro's Expo config plugin adds x86_64 to the app target's own list instead.
  s.pod_target_xcconfig  = { 'EXCLUDED_ARCHS[sdk=iphonesimulator*]' => 'x86_64' }
  s.homepage            = 'https://reactvision.xyz'
  s.license             = {:type => 'Copyright', :text => "Copyright 2025 ReactVision" }
  s.author              = 'ReactVision'
  s.requires_arc        = true
  s.platform            = :ios, '15.1'
  s.visionos.deployment_target = '1.0'
  s.dependency 'React'

  # visionOS requires CompositorServices for the immersive render loop.
  # Metal and MetalKit are available on both iOS and visionOS.
  s.visionos.frameworks = ['Metal', 'MetalKit', 'CompositorServices', 'ARKit']

  # ARCore frameworks and Firebase dependencies are weak-linked via post_install hook
  # This prevents linker errors when ARCore pods are not installed
  # The following frameworks are weakly linked when ARCore is enabled:
  #   - ARCoreBase, ARCoreGARSession, ARCoreCloudAnchors, ARCoreGeospatial,
  #     ARCoreSemantics, ARCoreTFShared
  #   - FBLPromises, GoogleDataTransport, GoogleUtilities
  #   - FirebaseABTesting, FirebaseCore, FirebaseCoreInternal,
  #     FirebaseInstallations, FirebaseRemoteConfig, FirebaseRemoteConfigInterop,
  #     FirebaseSharedSwift
  #
  # The weak linking is applied conditionally via the Expo plugin or manually
  # via post_install hook (see scripts/viro_post_install.rb for non-Expo users)
end
