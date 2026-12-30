#include "theme_shell.h"
#include "theme_art.h"
#include "modern_draw.h"
#include "font.h"
#include "app_icons.h"
#include "search_panel.h"
#include "wm_motion.h"
#include "../drivers/graphics.h"

namespace ThemeShell {
using namespace Theme;
static int smaller(int a,int b) { return a < b ? a : b; }
static int larger(int a,int b) { return a > b ? a : b; }

void Surface(int x,int y,int w,int h,int alpha) {
    const auto& p = C();
    const auto& d = Cur();
    int r = d.r_pop, border = 1;
    switch (d.depth) {
    case Depth::Soft:
        WMMotion::SoftShadow(x,y,w,h,r,22,10,(Dark()?140:70)*alpha/255,false);
        break;
    case Depth::Hard: {
        int dx = d.icons == Icons::Flat ? 0 : 6;
        MDraw::RoundRect(x+dx,y+6,w,h,r,Opaque(p.shadow),Alpha(p.shadow)*alpha/255);
        border = 2;
        break;
    }
    case Depth::Wide:
        ThemeArt::WideShadow(x,y,w,h,r,alpha*(Dark()?120:62)/255);
        border = 0;
        break;
    case Depth::Outline: border = 2; break;
    case Depth::Hairline: break;
    }
    MDraw::RoundRect(x,y,w,h,r,Opaque(p.panel),alpha);
    for (int i = 0; i < border; ++i)
        MDraw::RoundOutline(x+i,y+i,w-2*i,h-2*i,larger(0,r-i),Opaque(p.edge),alpha*Alpha(p.edge)/255);
}

void Label(int x,int y,int width,float px,const char* text,uint32_t ink,int face,bool center,bool caps) {
    if (!text || width < 1) return;
    char line[192];
    int n = 0;
    while (text[n] && n < (int)sizeof(line)-4) {
        char ch = text[n];
        line[n++] = caps && ch >= 'a' && ch <= 'z' ? ch - 32 : ch;
    }
    line[n] = 0;
    int tw = FontTTF::MeasureFaceText(face,px,line);
    if (text[n] || tw > width) {
        do {
            if (!n) return;
            while (--n && (line[n]&0xc0) == 0x80) {}
            line[n] = line[n+1] = line[n+2] = '.';
            line[n+3] = 0;
            tw = FontTTF::MeasureFaceText(face,px,line);
        } while (tw > width);
    }
    FontTTF::DrawFaceText(face,x+(center ? (width-tw)/2 : 0),y,px,line,Opaque(ink));
}

void DesktopTile(int id,int x,int y,int size,int baseline,const char* name,bool selected) {
    const auto& p = C();
    const auto& d = Cur();
    int cx = x+size/2;
    if (selected) MDraw::RoundRect(x-6,y-5,size+12,size+10,d.r_ctl,p.sel,255);
    if (d.icons == Icons::Line && d.depth == Depth::Hairline) {
        MDraw::Circle(cx,y+size/2,size/2,p.edge,255);
        MDraw::Circle(cx,y+size/2,size/2-2,p.panel,255);
        MDraw::AppTile(id,x+5,y+5,size-10);
    } else MDraw::AppTile(id,x,y,size);
    int width = smaller(size+26,FontTTF::MeasureText(14,name,true));
    uint32_t plate = selected ? p.sel : p.label;
    if (Alpha(plate)) MDraw::RoundRect(cx-width/2-5,baseline-4,width+10,20,smaller(9,d.r_ctl),Opaque(plate),255);
    Label(cx-width/2,baseline,width,14,name,selected ? p.text : p.labelInk,1,true);
}

// hit testing and drawing share every box. -1 outside, -2 padding, LAUNCH_SEARCH the
// search box, else the start menu's row (the switch in Taskbar::HandleClick).
int Launcher(int w,int h,int mx,int my,int alpha) {
    const auto& d = Cur();
    const auto& p = C();
    Box work = WorkArea(w,h);
    bool sheet = d.launcher == Launcher::Sheet;
    bool side = d.launcher == Launcher::Side;
    bool right = d.dock_edge == Edge::Right;
    int width = smaller(work.w-24,sheet ? 930 : side ? 380 : 490);
    int height = smaller(work.h-20,sheet ? 474 : side ? work.h : 532);
    int x = work.x + (work.w-width)/2, y = work.y + (sheet ? (work.h-height)/2 : side ? 10 : 20);
    if (side) x = right ? work.x+work.w-width-8 : work.x+8;
    if (width < 200 || height < 160) return -1;
    auto hit = [&](int l,int t,int a,int b){ return mx>=l && mx<l+a && my>=t && my<t+b; };
    int result = hit(x,y,width,height) ? -2 : -1;
    bool draw = alpha > 0;
    int r = d.r_ctl;
    if (draw) {
        if (sheet) Graphics::FillRectAlpha(0,0,w,h,Alpha(p.scrim)*alpha/255,p.scrim);
        Surface(x,y,width,height,alpha);
    }
    bool search = hit(x+12,y+10,width-24,42);
    if (search) result = LAUNCH_SEARCH;
    if (draw && alpha > 85) {
        uint32_t bg = search ? p.sel : p.card;
        MDraw::RoundRect(x+12,y+10,width-24,42,r,bg,alpha);
        SearchPanel::DrawGlyph(x+26,y+22,18,p.text,bg);
        Label(x+56,y+20,width-80,18,"Search apps, settings and files",p.text);
    }
    static const char* names[] = { "Terminal","Files","Calculator","Text Editor","Browser","Media Player",
        "Settings","Task Manager","Clock","Camera","","Restart Shell","Sign Out","Shut Down" };
    static const int icons[] = { AppIcons::TERMINAL,AppIcons::FILES,AppIcons::CALCULATOR,AppIcons::EDITOR,
        AppIcons::BROWSER,AppIcons::MEDIA,AppIcons::SETTINGS,AppIcons::TASKS,AppIcons::CLOCK,AppIcons::CAMERA };
    int count = sheet ? 8 : 10;
    int spacing = (height-120)/(sheet ? 2 : 10);
    if (side) spacing = smaller(spacing,64);   // a tall screen keeps the rows together
    bool grid = sheet && spacing >= 55;
    int cols = sheet ? 4 : 1;
    int col = (width-32)/cols;
    for (int i = 0; i < count; ++i) {
        int l = x+16+col*(i%cols), top = y+60+spacing*(i/cols);
        bool hot = hit(l,top,col,spacing);
        if (hot) result = i;
        if (!draw || alpha <= 85) continue;
        if (hot) MDraw::RoundRect(l,top,col-2,spacing-2,r,p.sel,alpha);
        int sz = smaller(grid ? 76 : side ? 44 : 32,spacing-(grid ? 32 : 6));
        int ix = grid ? l+(col-sz)/2 : l+10;
        int iy = top+(spacing-sz-(grid?26:0))/2;
        MDraw::AppTile(icons[i],ix,iy,sz);
        int tx = grid ? l+2 : ix+sz+14;
        Label(tx,grid ? iy+sz+6 : top+(spacing-18)/2,l+col-tx-4,16,names[i],p.text,1,grid,d.title_upper);
    }
    int n = sheet ? 5 : 3, cell = (width-24)/n;
    for (int i = 0; i < n; ++i) {
        int id = sheet && i < 2 ? 8+i : 14-n+i;
        int l = x+12+cell*i, top = y+height-48;
        bool hot = hit(l,top,cell,36);
        if (hot) result = id;
        if (!draw || alpha <= 85) continue;
        MDraw::RoundRect(l,top,cell-4,36,r,hot ? p.sel : p.card,alpha);
        Label(l,top+9,cell-4,14,names[id],p.text,1,true);
    }
    // new damage only while it fades or the hover moves: marking the scrim every
    // frame repainted the whole screen for as long as the menu was open.
    if (draw) {
        static int s_alpha = -1, s_hit = -1, s_w = 0, s_h = 0;
        static uint32_t s_gen = 0;
        const bool faded = alpha != s_alpha || w != s_w || h != s_h || Generation() != s_gen;
        if (sheet && faded) Graphics::MarkDirty(0,0,w,h);
        else if (faded || result != s_hit) Graphics::MarkDirty(x-56,y-45,width+112,height+116);
        s_alpha = alpha; s_hit = result; s_w = w; s_h = h; s_gen = Generation();
    }
    return result;
}

void Toast(int x,int y,int w,int h,int kind,const char* title,const char* body,int alpha) {
    const auto& d = Cur();
    const auto& p = C();
    bool sign = d.icons == Icons::Block;
    bool etched = d.depth == Depth::Hairline;
    uint32_t bg = sign ? 0xff111114 : p.panel;
    uint32_t ink = sign ? 0xffffc400 : p.text;
    uint32_t sub = sign ? 0xfff2efe6 : p.text2;
    if (sign) {
        MDraw::RoundRect(x-2,y-2,w+4,h+4,9,sub,alpha);
        MDraw::RoundRect(x,y,w,h,8,ink,alpha);
        MDraw::RoundRect(x+11,y,w-11,h,8,bg,alpha);
    } else {
        Surface(x,y,w,h,alpha);
        if (etched) MDraw::RoundRect(x+2,y+5,3,h-10,1,p.focus,alpha);
    }
    if (alpha < 64) return;
    int cx = x+38, cy = y+h/2;
    uint32_t accent = sign ? ink : kind == 3 ? p.danger : kind == 1 ? p.ok : p.focus;
    if (d.icons == Icons::Flat) {
        MDraw::Circle(cx,cy,20,p.edge,alpha);
        MDraw::Circle(cx,cy,18,0xff93dbe7,alpha);
    } else if (sign) MDraw::Circle(cx,cy,19,ink,alpha);
    else if (d.icons == Icons::Line) MDraw::Circle(cx-17,cy,3,accent,alpha);
    else MDraw::RoundRect(cx-17,cy-17,34,34,d.r_ctl,accent,alpha);
    uint32_t mark = sign || d.icons == Icons::Flat ? 0xff201726 : p.text;
    if (d.icons == Icons::Gradient || d.icons == Icons::Stamp) mark = p.panel;
    if (kind == 1) {
        // a drawn tick
        for (int i = 0; i <= 5; ++i) MDraw::Circle(cx-7+i,cy+i,2,mark,alpha);
        for (int i = 0; i <= 9; ++i) MDraw::Circle(cx-2+i,cy+5-i,2,mark,alpha);
    } else Label(cx-13,cy-12,26,20,kind ? "!" : "i",mark,1,true);
    int tx = x+67;
    bool two = body && body[0];
    Label(tx,cy-(two?20:10),w-126,16,title,ink,sign ? 3 : 1,false,sign);
    if (two) Label(tx,cy+3,w-83,14,body,sub,sign ? 2 : 0);
    Label(x+w-49,y+15,42,12,"now",sign ? ink : sub,sign || etched ? 2 : 0);
}
}
