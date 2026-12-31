package com.viro.androidxrtest;

import android.app.Activity;
import android.os.Bundle;
import android.widget.ScrollView;
import android.widget.TextView;

/**
 * Prints what the Android XR OpenXR runtime exposes: extensions, system
 * properties, blend modes and view configuration. The same text goes to
 * logcat under "AndroidXRProbe".
 */
public class MainActivity extends Activity {

    static {
        System.loadLibrary("androidxr_probe");
    }

    private native String nativeProbe(Activity activity);

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        TextView text = new TextView(this);
        text.setTextSize(14);
        text.setPadding(32, 32, 32, 32);
        text.setText(nativeProbe(this));

        ScrollView scroll = new ScrollView(this);
        scroll.addView(text);
        setContentView(scroll);
    }
}
