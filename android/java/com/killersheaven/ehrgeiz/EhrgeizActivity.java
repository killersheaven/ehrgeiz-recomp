package com.killersheaven.ehrgeiz;

import org.libsdl.app.SDLActivity;

public class EhrgeizActivity extends SDLActivity {
    @Override
    protected String[] getLibraries() {
        return new String[] { "SDL2", "main" };
    }
}
