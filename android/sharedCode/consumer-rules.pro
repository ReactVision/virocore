# R8 rules shipped inside the renderer AAR (viroreact / virocore) and applied to
# every app that minifies with it. Apps should not need their own copy.

# libviro_renderer and libviro_arcore find these classes, fields and methods by
# name through JNI (FindClass / GetMethodID / GetFieldID), and Java code calls
# the native methods by their mangled names.
-keep class com.viro.** { *; }

# ---------------------------------------------------------------------------
# Google VR SDK (libs/gvr/sdk-common-1.180.0.aar, used by ViroViewGVR for
# Cardboard / Daydream). Google archived the SDK in 2019 and it is no longer on
# any public Maven repository, so these rules live with the vendored copy.
#
# libgvr.so looks up GvrApi$PoseTracker, VrParamsProviderJni,
# ExternalSurfaceManager and other classes by name. The SDK's own proguard.txt
# keeps only the @UsedByNative ones, so keep the package whole.
-keep class com.google.vr.** { *; }

# The SDK's nano logging protos (com.google.common.logging.nano.Vr) reference
# classes that were never published with it. These are exactly the classes R8
# reports as missing for the openxrtest release build when the lines below are
# removed; any other missing class still fails the build:
#
# - com.google.protobuf.nano.NanoEnumValue: a Google-internal annotation. It is
#   not in any protobuf-javanano release on Maven Central (3.0.0-alpha-7, 3.1.0,
#   3.2.0rc2). It is only used as an annotation, and ART skips annotations whose
#   type cannot be loaded.
-dontwarn com.google.protobuf.nano.NanoEnumValue
# - com.google.common.logging.Vr$...: the non-nano enum classes named in the
#   NanoEnumValue(legacy = ...) annotation values above. Google-internal.
-dontwarn com.google.common.logging.Vr$VREvent$Cyclops$Share$Type
-dontwarn com.google.common.logging.Vr$VREvent$Eva$CameraFirmwareUpdate$UpdateOutcome
-dontwarn com.google.common.logging.Vr$VREvent$Eva$ExportMedia$Type
-dontwarn com.google.common.logging.Vr$VREvent$Eva$FileTransfer$FileType
-dontwarn com.google.common.logging.Vr$VREvent$Eva$FileTransfer$Outcome
-dontwarn com.google.common.logging.Vr$VREvent$Eva$FileTransfer$TransferInterface
-dontwarn com.google.common.logging.Vr$VREvent$Eva$Pairing$Outcome
-dontwarn com.google.common.logging.Vr$VREvent$Eva$SelectionAction$ActionEntryPoint
-dontwarn com.google.common.logging.Vr$VREvent$Eva$SelectionAction$ActionOutcome
-dontwarn com.google.common.logging.Vr$VREvent$Eva$View$MediaType
-dontwarn com.google.common.logging.Vr$VREvent$Eva$View$TriggerAction
-dontwarn com.google.common.logging.Vr$VREvent$Eva$View$ViewSource
-dontwarn com.google.common.logging.Vr$VREvent$Eva$View$ViewType
-dontwarn com.google.common.logging.Vr$VREvent$Eva$WigglegramGeneration$Status
-dontwarn com.google.common.logging.Vr$VREvent$Vr180Creator$VideoQuality
# - Vr$VREvent$VrCore$DashboardEvent has one field typed as a protobuf-lite
#   message from Google's internal performance logging
#   (logs.proto.wireless.performance.mobile.MemoryMetric). No SDK class
#   outside the logging protos refers to DashboardEvent, and the SDK only
#   parses SdkConfigurationRequest and CardboardDevice$DeviceParams, neither of
#   which contains one, so its protobuf-lite path in writeTo / mergeFrom does
#   not run in an app.
-dontwarn logs.proto.wireless.performance.mobile.MemoryMetric$AndroidMemoryStats
-dontwarn com.google.protobuf.CodedOutputStream
-dontwarn com.google.protobuf.GeneratedMessageLite
-dontwarn com.google.protobuf.MessageLite
-dontwarn com.google.protobuf.Parser
