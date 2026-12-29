package com.example.handwrittennotes;

import android.content.Intent;

import org.libsdl.app.SDLActivity;

/**
 * Launcher activity. SDLActivity does the native work: it loads libSDL3.so and
 * libmain.so and calls our C++ main() (renamed SDL_main) on a dedicated thread.
 * Android-specific customizations live here.
 */
public class NotesActivity extends SDLActivity {
    /**
     * Forwards command-line arguments from the launching intent to native
     * main(), e.g.
     *   adb shell am start -n com.example.handwrittennotes/.NotesActivity \
     *       --es app_args "--perf-log --swap-interval 0"
     */
    @Override
    protected String[] getArguments() {
        Intent intent = getIntent();
        String args = intent != null ? intent.getStringExtra("app_args") : null;
        if (args == null) return new String[0];
        args = args.trim();
        if (args.isEmpty()) return new String[0];
        return args.split("\\s+");
    }
}
