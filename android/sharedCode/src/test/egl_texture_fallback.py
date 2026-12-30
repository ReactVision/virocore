#!/usr/bin/env python3
"""Run from the repo root: python3 android/sharedCode/src/test/egl_texture_fallback.py.

A JDK 17+ is required. The small EGL types model driver outcomes without a GPU
or Android SDK. They are compiled only in a temporary directory.
"""
import pathlib
import shutil
import subprocess
import tempfile

SOURCE = (
    pathlib.Path(__file__).resolve().parents[1]
    / "main/java/com/viro/core/ViroEGLTextureWindowSurfaceFactory.java"
)

FIXTURES = {
    "TextureFallbackHarness.java": "import com.viro.core.ViroEGLTextureWindowSurfaceFactory;\nimport javax.microedition.khronos.egl.*;\nimport java.util.*;\npublic class TextureFallbackHarness {\n   static final class Driver implements EGL10 {\n     final EGLSurface result = new EGLSurface();\n     EGLSurface first = result;\n     EGLSurface second = result;\n     int eglError = EGL_BAD_ATTRIBUTE;\n     int errorReads = 0;\n     boolean throwOnCreate;\n     final List<int[]> attributes = new ArrayList<>();\n     public EGLSurface eglCreateWindowSurface(EGLDisplay d,EGLConfig c,Object w,int[] a) {\n       attributes.add(a.clone());\n       if(throwOnCreate) throw new IllegalArgumentException(\"destroyed\");\n       return attributes.size()==1 ? first : second;\n     }\n     public boolean eglDestroySurface(EGLDisplay d,EGLSurface s) { return true; }\n     public int eglGetError() { errorReads++; return eglError; }\n   }\n   static void check(boolean expr,String explanation) { if(!expr) throw new AssertionError(explanation); }\n   static EGLSurface create(Driver d) {\n     EGLSurface r = new ViroEGLTextureWindowSurfaceFactory().createWindowSurface(d,new EGLDisplay(),new EGLConfig(),new Object());\n     check(Arrays.equals(d.attributes.get(0), new int[]{0x309d,0x3089,EGL10.EGL_NONE}),\"always prefer sRGB\");\n     return r;\n   }\n   public static void main(String[] args) {\n     Driver srgb=new Driver(); check(create(srgb)==srgb.result && srgb.attributes.size()==1 && srgb.errorReads==0,\"sRGB success\");\n     for(EGLSurface unavailable : new EGLSurface[]{EGL10.EGL_NO_SURFACE, null}) {\n       Driver d=new Driver(); d.first=unavailable;\n       check(create(d)==d.result && d.attributes.size()==2 && d.errorReads==1,\"retry on rejected colorspace\");\n       check(Arrays.equals(d.attributes.get(1),new int[]{EGL10.EGL_NONE}),\"fallback has no colorspace\");\n     }\n     Driver repeatedlyFails=new Driver(); repeatedlyFails.first=EGL10.EGL_NO_SURFACE; repeatedlyFails.second=EGL10.EGL_NO_SURFACE;\n     check(create(repeatedlyFails)==EGL10.EGL_NO_SURFACE && repeatedlyFails.attributes.size()==2 && repeatedlyFails.errorReads==1,\"no second retry; preserve fallback error\");\n     for(int error : new int[]{EGL10.EGL_BAD_NATIVE_WINDOW, EGL10.EGL_BAD_ALLOC, EGL10.EGL_BAD_MATCH}) {\n       Driver d=new Driver(); d.first=EGL10.EGL_NO_SURFACE; d.eglError=error;\n       check(create(d)==EGL10.EGL_NO_SURFACE && d.attributes.size()==1 && d.errorReads==1,\"unrelated EGL error not retried\");\n       check(android.util.Log.last.endsWith(Integer.toHexString(error)),\"original EGL error logged\");\n     }\n     Driver throwsOnCreate=new Driver(); throwsOnCreate.throwOnCreate=true;\n     check(create(throwsOnCreate)==null && throwsOnCreate.attributes.size()==1 && throwsOnCreate.errorReads==0,\"preserve invalid native window exception behavior\");\n     System.out.println(\"PASS: preserved sRGB, two invalid-surface representations, bounded/rejected default, three unrelated errors, and invalid-window exception (8 cases)\");\n   }\n}\n",
    "android/opengl/GLSurfaceView.java": "package android.opengl; public class GLSurfaceView {}",
    "android/util/Log.java": "package android.util; public class Log { public static String last; public static int i(String t,String m) {last=m;return 0;} public static int e(String t,String m) {last=m;return 0;} public static int e(String t,String m,Throwable e) {last=m;return 0;} }",
    "com/viro/core/internal/GLTextureView.java": "package com.viro.core.internal; import javax.microedition.khronos.egl.*; public class GLTextureView { public interface EGLWindowSurfaceFactory { EGLSurface createWindowSurface(EGL10 gl,EGLDisplay d,EGLConfig c,Object w); void destroySurface(EGL10 gl,EGLDisplay d,EGLSurface s); } }",
    "javax/microedition/khronos/egl/EGL10.java": "package javax.microedition.khronos.egl; public interface EGL10 { EGLSurface EGL_NO_SURFACE=new EGLSurface(); int EGL_NONE=0x3038, EGL_BAD_ATTRIBUTE=0x3004, EGL_BAD_NATIVE_WINDOW=0x300B, EGL_BAD_ALLOC=0x3003, EGL_BAD_MATCH=0x3009; EGLSurface eglCreateWindowSurface(EGLDisplay d,EGLConfig c,Object w,int[] attrs); int eglGetError(); boolean eglDestroySurface(EGLDisplay d,EGLSurface s); }",
    "javax/microedition/khronos/egl/EGLConfig.java": "package javax.microedition.khronos.egl; public class EGLConfig {}",
    "javax/microedition/khronos/egl/EGLDisplay.java": "package javax.microedition.khronos.egl; public class EGLDisplay {}",
    "javax/microedition/khronos/egl/EGLSurface.java": "package javax.microedition.khronos.egl; public class EGLSurface {}\n"
}


def main():
    compiler = ["javac"] if shutil.which("javac") else [
        "java", "-m", "jdk.compiler/com.sun.tools.javac.Main"
    ]
    with tempfile.TemporaryDirectory(prefix="viro-egl-texture-") as directory:
        root = pathlib.Path(directory)
        paths = []
        for name, source in FIXTURES.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(source, encoding="utf-8")
            paths.append(str(path))
        subprocess.run([*compiler, "-d", str(root), str(SOURCE), *paths], check=True)
        subprocess.run(["java", "-cp", str(root), "TextureFallbackHarness"], check=True)


if __name__ == "__main__":
    main()
