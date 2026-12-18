package org.defjamffny.android;

final class GameWindow8 {
    private GameWindow8() {}
    @SuppressWarnings("deprecation")
    static void apply(android.app.Activity activity) {
        android.view.Window window=activity.getWindow();
        android.view.WindowManager.LayoutParams p=window.getAttributes();
        int mode=android.os.Build.VERSION.SDK_INT>=30
            ? android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
            : android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        if(p.layoutInDisplayCutoutMode!=mode){
            p.layoutInDisplayCutoutMode=mode;
            window.setAttributes(p);
        }
        window.setNavigationBarColor(android.graphics.Color.BLACK);
        if(android.os.Build.VERSION.SDK_INT>=30){
            window.setDecorFitsSystemWindows(false);
            android.view.WindowInsetsController c=window.getInsetsController();
            if(c!=null){
                c.setSystemBarsBehavior(android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                c.hide(android.view.WindowInsets.Type.systemBars());
            }
        }else{
            window.getDecorView().setSystemUiVisibility(android.view.View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                | android.view.View.SYSTEM_UI_FLAG_FULLSCREEN | android.view.View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | android.view.View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | android.view.View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                | android.view.View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        }
    }
}
