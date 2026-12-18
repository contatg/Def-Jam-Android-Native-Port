package org.defjamffny.android;

import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;

/** Menu-only Xbox bindings. Never reads or changes the custom fight layout. */
public final class XboxMenuControlsView extends View {
    private final DefJamActivity activity;
    private final Paint paint=new Paint(Paint.ANTI_ALIAS_FLAG);
    private final TouchDpadLayout dpad=new TouchDpadLayout();
    private final String[] names={"A","B","X","Y","LT","RT","LB","RB"};
    private final int[] bindings={1,3,0,2,6,7,4,5};
    private final int[] keys={KeyEvent.KEYCODE_K,KeyEvent.KEYCODE_L,KeyEvent.KEYCODE_J,KeyEvent.KEYCODE_I,KeyEvent.KEYCODE_Q,KeyEvent.KEYCODE_E,KeyEvent.KEYCODE_U,KeyEvent.KEYCODE_O};
    private final int[] settingsIndex={MenuTouchSettings.A,MenuTouchSettings.B,MenuTouchSettings.X,MenuTouchSettings.Y,MenuTouchSettings.LT,MenuTouchSettings.RT,MenuTouchSettings.LB,MenuTouchSettings.RB};
    private boolean onlineMode;
    private final int[] directions={KeyEvent.KEYCODE_NUMPAD_8,KeyEvent.KEYCODE_NUMPAD_2,
            KeyEvent.KEYCODE_NUMPAD_4,KeyEvent.KEYCODE_NUMPAD_6};
    private final RectF[] boxes=new RectF[names.length];
    private final Map<Integer,Set<Integer>> pointers=new HashMap<>();
    private final Set<Integer> held=new HashSet<>();
    private static final String[] ARROWS={"▲","▼","◀","▶"};
    private final RectF arrow=new RectF();
    private float radius;
    private final MenuTouchSettings settings;
    public XboxMenuControlsView(DefJamActivity context){
        super(context);activity=context;setFocusable(false);settings=MenuTouchSettings.read(context);
        setContentDescription(UiText.t("Use A, B and the D-pad to navigate menus"));
        for(int i=0;i<boxes.length;i++)boxes[i]=new RectF();
    }
    private float dp(float v){return v*getResources().getDisplayMetrics().density;}
    public void setOnlineMode(boolean value){
        if(onlineMode==value)return;
        releaseAll();onlineMode=value;onSizeChanged(getWidth(),getHeight(),getWidth(),getHeight());invalidate();
    }
    private int count(){return names.length;}
    @Override protected void onSizeChanged(int w,int h,int oldw,int oldh){
        releaseAll();radius=Math.min(h*.068f,w*.04f);
        for(int i=0;i<boxes.length;i++){
            int index=settingsIndex[i];
            float hw=radius*settings.size[index],hh=hw;
            if(i>=4){hw*=1.1f;hh*=.65f;}
            float x=MenuTouchSettings.center(settings.x[index],w,hw);
            float y=MenuTouchSettings.center(settings.y[index],h,hh);
            boxes[i].set(x-hw,y-hh,x+hw,y+hh);
        }
        dpad.x=settings.x[2];dpad.y=settings.y[2];dpad.scale=settings.size[2];dpad.layout(w,h,h*.075f);
    }
    private static int faded(int color,float alpha) {
        return (color & 0x00ffffff) | (Math.round(Color.alpha(color)*alpha) << 24);
    }
    private static native int nativePoster16();
    private int posterState(){
        if(onlineMode || !isShown() || !hasWindowFocus() || DefJamActivity.nativeOnlineSession())return -1;
        return nativePoster16();
    }
    // The game draws its poster wall in the left part of the presentation rectangle.
    static int posterAt(float x,float y,int w,int h,int state){
        if(state<0 || w<=0 || h<=0)return -1;
        float aspect=(state>>>4)/10000f;
        float vw=aspect>0?Math.min(w,h*aspect):w;
        float vh=aspect>0?Math.min(h,w/aspect):h;
        x=(x-(w-vw)*.5f)/vw;
        y=(y-(h-vh)*.5f)/vh;
        if(x<.10f || x>=.406f || y<.251f || y>=.791f)return -1;
        int col=x<.20f?0:x<.302f?1:2;
        int row=y<.44f?0:y<.607f?1:2;
        return row*3+col;
    }
    static int step16(int focus,int goal){
        if(focus/3!=goal/3)return focus<goal?1:0;
        return focus==goal?-1:focus<goal?3:2;
    }
    private int goal=-1,pulse=-1,previous=-1,steps,checks;
    private boolean gesture;
    private float downX,downY;
    private int downState;
    private void endPulse(){
        int old=pulse;pulse=-1;
        if(old>=0)send(old,false);
    }
    private void stopRoute(){
        removeCallbacks(advance);goal=-1;endPulse();
    }
    private void press(int key){
        pulse=key;send(key,true);invalidate();postDelayed(advance,85);
    }
    private final Runnable advance=new Runnable(){
        public void run(){
            if(pulse>=0){
                endPulse();invalidate();
                if(goal>=0)postDelayed(this,65);
                return;
            }
            if(goal<0)return;
            int state=posterState();
            if(state<0 || ++checks>28){stopRoute();return;}
            int now=state&15;
            if(previous==now){postDelayed(this,30);return;}
            int dir=step16(now,goal);
            if(dir<0){goal=-1;press(keys[0]);return;}
            if(++steps>4){stopRoute();return;}
            previous=now;press(directions[dir]);
        }
    };
    private void finishGesture(float x,float y){
        float dx=x-downX,dy=y-downY;
        float dist=Math.max(Math.abs(dx),Math.abs(dy));
        if(dist>Math.max(dp(22),getHeight()*.075f)){
            press(directions[Math.abs(dx)>Math.abs(dy)?(dx>0?3:2):(dy>0?1:0)]);
            return;
        }
        if(dist>dp(10))return;
        int state=posterState(),w=getWidth(),h=getHeight();
        if(state!=downState)return;
        int slot=posterAt(x,y,w,h,state);
        if(slot>=0 && slot==posterAt(downX,downY,w,h,state)){
            goal=slot;previous=-1;steps=checks=0;advance.run();
        }
    }
    private static void shape(Canvas c,RectF r,boolean round,Paint paint,float unit){
        if(round)c.drawOval(r,paint);
        else c.drawRoundRect(r,unit*7,unit*7,paint);
    }
    private void cap(Canvas c,RectF r,int key,int accent,float alpha,boolean round,String glyph,float size){
        boolean down=held.contains(key)||pulse==key;
        face16(c,r,paint,dp(1),down,accent,alpha,round,glyph,size);
    }
    static void face16(Canvas c,RectF r,Paint paint,float unit,boolean down,int accent,float alpha,boolean round,String glyph,float size){
        int save=c.save();
        if(down)c.scale(.93f,.93f,r.centerX(),r.centerY());
        paint.setStyle(Paint.Style.FILL);
        paint.setColor(faded(down?0xe42a3037:0x98101318,alpha));shape(c,r,round,paint,unit);
        if(down){paint.setColor(faded((accent&0xffffff)|0x58000000,alpha));shape(c,r,round,paint,unit);}
        paint.setStyle(Paint.Style.STROKE);paint.setStrokeWidth(unit*(down?1.8f:1.1f));
        paint.setColor(faded(accent,alpha*(down?1f:.80f)));shape(c,r,round,paint,unit);
        float inset=unit*2.5f;
        if(Math.min(r.width(),r.height())>inset*4){
            c.save();c.scale(1-2*inset/r.width(),1-2*inset/r.height(),r.centerX(),r.centerY());paint.setStrokeWidth(unit*.65f);
            paint.setColor(faded(0x38ffffff,alpha));shape(c,r,round,paint,unit);c.restore();
        }
        paint.setStyle(Paint.Style.FILL);paint.setColor(faded(down?Color.WHITE:accent,alpha));
        paint.setTypeface(android.graphics.Typeface.DEFAULT_BOLD);paint.setTextAlign(Paint.Align.CENTER);
        paint.setTextSize(size);
        c.drawText(glyph,r.centerX(),r.centerY()-(paint.ascent()+paint.descent())*.5f,paint);
        c.restoreToCount(save);
    }
    @Override protected void onDraw(Canvas c){
        for(int i=0;i<count();i++){
            int index=settingsIndex[i];
            RectF r=boxes[i];
            cap(c,r,keys[i],ControllerGlyphs127.color(bindings[i],settings.playStation),settings.alpha[index],i<4,
                ControllerGlyphs127.label(bindings[i],settings.playStation),Math.min(dp(22)*settings.size[index],r.width()*.39f));
        }
        for(int i=0;i<4;i++){
            float half=dpad.cell*.48f;arrow.set(dpad.cx[i]-half,dpad.cy[i]-half,dpad.cx[i]+half,dpad.cy[i]+half);RectF r=arrow;
            cap(c,r,directions[i],0xffe6ae43,settings.alpha[2],false,ARROWS[i],dpad.cell*.48f);
        }
    }
    private Set<Integer> keysAt(float x,float y){
        Set<Integer> set=new HashSet<>();
        int flags=dpad.directionsAt(x,y);
        for(int i=0;i<4;i++)if((flags&(1<<i))!=0)set.add(directions[i]);
        for(int i=0;i<count();i++)if(boxes[i].contains(x,y)){set.add(keys[i]);break;}
        return set;
    }
    @Override public boolean onTouchEvent(MotionEvent e){
        int action=e.getActionMasked(),changed=e.getActionIndex();
        if(action==MotionEvent.ACTION_CANCEL){releaseAll();return true;}
        if(action==MotionEvent.ACTION_DOWN){
            stopRoute();invalidate();
            downX=e.getX();downY=e.getY();
            gesture=!onlineMode && !dpad.contains(downX,downY) && keysAt(downX,downY).isEmpty();
            if(gesture)downState=posterState();
        }
        if(gesture){
            if(action==MotionEvent.ACTION_POINTER_DOWN)gesture=false;
            else {
                if(action==MotionEvent.ACTION_UP){gesture=false;finishGesture(e.getX(),e.getY());}
                return true;
            }
        }
        if(action==MotionEvent.ACTION_UP||action==MotionEvent.ACTION_POINTER_UP)pointers.remove(e.getPointerId(changed));
        for(int i=0;i<e.getPointerCount();i++){
            if((action==MotionEvent.ACTION_UP||action==MotionEvent.ACTION_POINTER_UP)&&i==changed)continue;
            pointers.put(e.getPointerId(i),keysAt(e.getX(i),e.getY(i)));
        }
        Set<Integer> wanted=new HashSet<>();for(Set<Integer> set:pointers.values())wanted.addAll(set);
        for(int key:new HashSet<>(held))if(!wanted.contains(key))send(key,false);
        for(int key:wanted)if(!held.contains(key))send(key,true);
        if(!held.equals(wanted))invalidate();
        held.clear();held.addAll(wanted);if(action==MotionEvent.ACTION_UP)releaseAll();return true;
    }
    private void send(int key,boolean down){activity.sendMenuKey(key,down);}
    public void releaseAll(){gesture=false;stopRoute();invalidate();for(int key:new HashSet<>(held))send(key,false);held.clear();pointers.clear();}
    @Override public void onWindowFocusChanged(boolean focus){
        super.onWindowFocusChanged(focus);if(!focus)releaseAll();
    }
    @Override protected void onDetachedFromWindow(){releaseAll();super.onDetachedFromWindow();}
}
