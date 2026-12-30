#pragma once
#include "tile_style.h"

namespace TileArt {
inline uint32_t mix(uint32_t a, uint32_t b, int t) {
    uint32_t rb = ((a&0xff00ff)*(256-t)+(b&0xff00ff)*t)>>8;
    uint32_t g = ((a&0xff00)*(256-t)+(b&0xff00)*t)>>8;
    return 0xff000000 | (rb&0xff00ff) | (g&0xff00);
}

// high resolution master for the premultiplied area filter in each atlas.
struct Painter {
    uint32_t* px;
    uint32_t ink, accent;
    int weight;
    void box(int l, int t, int r, int b, int rad, uint32_t c, uint32_t bottom = 0) {
        for (int y = t; y < b; ++y) {
            int dy = y < t+rad ? t+rad-y : y >= b-rad ? y-b+rad+1 : 0;
            uint32_t row = bottom ? mix(c,bottom,(y-t)*256/(b-t)) : c;
            for (int x = l; x < r; ++x) {
                int dx = x < l+rad ? l+rad-x : x >= r-rad ? x-r+rad+1 : 0;
                if (dx*dx+dy*dy <= rad*rad) px[y*side+x] = row;
            }
        }
    }
    void ring(int x, int y, int w, int h, uint32_t c) {
        int a = w-weight, b = h-weight;
        for (int j = -h; j <= h; ++j)
            for (int i = -w; i <= w; ++i)
                if (i*i*h*h + j*j*w*w <= w*w*h*h &&
                    (a <= 0 || b <= 0 || i*i*b*b + j*j*a*a >= a*a*b*b))
                    px[(y+j)*side+x+i] = c;
    }
    void stroke(int x, int y, int u, int v, uint32_t c) {
        int dx = u-x, dy = v-y;
        int n = (dx<0?-dx:dx) + (dy<0?-dy:dy);
        int r = weight/2;
        for (int i = 0; i <= n; ++i) {
            int a = x+i*dx/n, b = y+i*dy/n;
            box(a-r,b-r,a+r+1,b+r+1,r,c);
        }
    }
    void glyph(int id) {
        auto line = [&](int x,int y,int u,int v){ stroke(x,y,u,v,ink); };
        auto mark = [&](int x,int y,int u,int v){ stroke(x,y,u,v,accent); };
        auto rect = [&](int l,int t,int r,int b){
            line(l,t,r,t); line(r,t,r,b); line(r,b,l,b); line(l,b,l,t);
        };
        switch (id) {
        case 0:
            line(34,39,51,56); line(51,56,34,73); mark(58,74,80,74); break;
        case 1:
            line(30,76,30,36); line(30,36,48,36); line(48,36,55,44); line(55,44,82,44);
            line(82,44,82,76); line(82,76,30,76); mark(30,54,82,54); break;
        case 2:
            rect(32,32,80,80); weight = 4;
            mark(40,46,52,46); mark(46,40,46,52); mark(61,46,72,46);
            mark(41,62,51,72); mark(51,62,41,72); mark(61,63,72,63); mark(61,71,72,71); break;
        case 3:
            line(32,79,38,62); line(38,62,70,30); line(70,30,82,42);
            line(82,42,50,74); line(50,74,32,79); mark(61,39,73,51); break;
        case 4:
            line(30,42,36,42); line(56,42,82,42); ring(46,42,11,11,accent);
            line(30,70,56,70); line(76,70,82,70); ring(66,70,11,11,accent); break;
        case 5: case 9:
            ring(56,56,29,29,ink); mark(31,56,81,56);
            if (weight > 6) weight = 6;
            ring(56,56,13,28,accent); break;
        case 6:
            line(33,71,33,54); mark(48,71,48,34); line(63,71,63,48); mark(78,71,78,40); break;
        case 7:
            rect(28,35,84,77); weight = 4;
            mark(50,46,67,56); mark(67,56,50,66); mark(50,66,50,46); break;
        case 8:
            line(27,54,56,30); line(56,30,85,54); line(36,48,36,80);
            line(36,80,76,80); line(76,80,76,48); mark(56,80,56,64); break;
        case 11:
            ring(56,56,29,29,ink); mark(56,39,56,56); mark(56,56,69,64); break;
        case 12:
            ring(56,43,13,15,accent); rect(33,44,79,80); break;
        case 13:
            rect(27,41,85,79); line(43,41,48,33); line(48,33,64,33); line(64,33,69,41);
            ring(56,60,13,13,accent); break;
        default:
            rect(36,29,76,83); mark(46,48,66,48); mark(46,63,63,63); break;
        }
    }
};

inline void paint(uint32_t* px, int id, const StyleData& t, bool dark) {
    for (int i = 0; i < side*side; ++i) px[i] = 0;
    int s = slot(id);
    uint32_t c = t.apps[s] | 0xff000000, white = 0xffffffff;
    uint32_t ink = t.glyph[s] ? t.glyph[s] : t.ink ? t.ink : white;
    Painter p{px,ink,ink,6};
    if (id == folder) {
        if (t.style == Line) {
            p.ink = t.text; p.accent = t.focus;
            p.box(6,26,44,45,4,t.text); p.box(6,37,106,96,5,t.text);
            p.box(11,31,39,45,2,t.card); p.box(11,42,101,91,2,t.card);
            p.box(11,52,101,56,0,t.focus);
        } else {
            uint32_t edge = t.style == Gradient ? mix(c,0,72) : t.edge;
            p.box(4,24,48,54,6,edge); p.box(4,34,108,96,7,edge);
            p.box(10,30,42,50,3,c); p.box(10,40,102,54,2,c);
            p.box(10,48,102,65,2,white);
            p.box(9,56,103,91,4,mix(c,white,65),c);
        }
        return;
    }
    switch (t.style) {
    case Gradient:
        p.box(3,4,109,110,28,0x40000000);
        p.box(3,1,109,106,28,mix(c,white,105));
        p.box(3,4,109,106,27,mix(c,white,63),mix(c,0,46)); break;
    case Flat:
        p.box(4,9,108,111,51,t.edge); p.box(4,2,108,106,51,t.edge);
        p.box(9,7,103,101,46,mix(c,white,133));
        p.box(9,13,103,101,44,mix(c,0,43)); p.box(9,14,103,94,40,c);
        p.weight = 7; break;
    case Line:
        p.ink = t.text; p.accent = t.focus; p.weight = 4; break;
    case Stamp:
        p.box(8,8,112,112,6,t.edge); p.box(0,0,105,105,6,t.edge);
        p.box(4,4,101,101,3,t.card); p.weight = 7;
        p.ink = p.accent = dark ? mix(c,white,123) : c; break;
    case Block:
        p.box(1,1,111,111,54,c); p.weight = 8; break;
    default: return;
    }
    p.glyph(id);
}
}
