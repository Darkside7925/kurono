
KWALL('sorbet',mode=>{
 const night=mode==='dark',base=night?'#2c254c':'#ffe7ab',pith=night?'#ffe2bd':'#fff4d9',leaf=night?'#22877a':'#148967',vein=night?'#67d8a3':'#8bd690',ink=night?'#16132d':'#492541';
 const group=(x,y,r,s,body)=>`<g transform="translate(${x} ${y}) rotate(${r}) scale(${s})">${body}</g>`;
 const circle=(x,y,r,c)=>`<circle cx="${x}" cy="${y}" r="${r}" fill="${c}"/>`;
 const path=(d,c)=>`<path d="${d}" fill="${c}"/>`;
 const repeat=(n,fn)=>Array.from({length:n},(_,i)=>fn(i)).join('');
 const sprig=(x,y,r,s)=>group(x,y,r,s,path('M0 0Q-16-112 145-67Q127 22 0 0',leaf)+path('M0 0Q36 -59 145-67Q127 22 0 0',night?'#26685f':'#0e7058')+path('M0 0Q55-47 116-58Q50-39 0 0',vein));
 function citrus(x,y,s,r,flavor){
   const [peel,a,b]=flavor;
   const pulp=repeat(10,i=>group(0,0,36*i,1,
    path('M9 1.9Q8 1 12 1.5L74 1.5Q81 2 81 9A79 79 0 0 1 71 41Q68 47 62 43L10 5Q8 3 9 1.9',i%3?a:b)+
    path('M20 5L69 6Q74 6 73 10L47 10ZM32 16L61 25Q66 29 60 29ZM21 9L42 12L40 14Z', '#fff5b953')+
    (i%3===1?path('M32 11Q51 11 45 17Q42 21 32 11',pith):'')));
   return group(x,y,r,s,circle(0,0,100,peel)+circle(0,0,88,pith)+pulp+
     '<circle r="94" fill="none" stroke="#fff4c993" stroke-width="1.7" stroke-dasharray=".1 11.709" stroke-linecap="round"/>');
 }
 const pink=['#fa795f','#f43f5e','#ff645f'],orange=['#ff893b','#ffa522','#ff8626'],lime=['#67b84c','#b6d951','#97cf53'];
 const flower=(x,y,s)=>group(x,y,12,s,repeat(7,i=>`<ellipse transform="rotate(${i*360/7})" rx="12" ry="21" cy="-18" fill="${pith}"/>`)+circle(0,0,13,'#ffb02c'));
 const cherry=(x,y,s,rot)=>group(x,y,rot,s,
 `<path d="M0 110Q46 54 35 0Q86 36 90 80" fill="none" stroke="${leaf}" stroke-width="6" stroke-linecap="round"/>`+
 sprig(38,1,18,.65)+[[0,110],[90,84]].map(([a,b])=>group(a,b,0,1,circle(0,0,44,'#e93e60')+path('M-35 26Q21 45 40-18A44 44 0 0 1 -35 26','#bc224c')+circle(-16,-15,8,'#ffa89b'))).join(''));
 const spark=(x,y,s)=>group(x,y,8,s,path('M0-22Q2-2 17 0Q2 2 0 22Q-2 2-17 0Q-2-2 0-22',night?'#ffe997':'#fffdf3'));
 return `<svg viewBox="0 0 1440 900" preserveAspectRatio="xMidYMid slice">
 <rect width="1440" height="900" fill="${base}"/>
 ${path('M0 300Q190 360 316 225T672 89T939 0H0Z',night?'#474079':'#ffb7a1')}
 ${path('M-20 444Q229 351 390 593T876 741Q1208 644 1460 789V920H-20Z',night?'#17445b':'#8adac6')}
 ${path('M887 -10Q818 209 958 286T1274 540Q1321 717 1460 665V-10Z',night?'#52305d':'#ffb2ba')}
 ${sprig(1173,122,-45,1.65)+sprig(1121,144,-91,1.16)+sprig(1138,187,-161,1.43)+sprig(1220,278,44,2)}
 ${citrus(1120,227,1.98,-17,pink)+citrus(1335,468,1.31,40,orange)}
 ${sprig(157,743,-61,1.32)+sprig(148,760,-131,1.25)+sprig(242,775,8,1.48)+citrus(188,823,1.91,12,orange)}
 ${sprig(49,135,64,1.51)+citrus(-29,225,1.46,27,lime)+cherry(323,62,1.08,-32)}
 ${sprig(1323,788,5,1.4)+sprig(1309,818,-52,1.2)+citrus(1398,919,1.57,-28,lime)+cherry(1172,666,1.14,13)}
 ${flower(944,94,.79)+flower(88,421,.85)+flower(1033,793,.84)+flower(410,843,.58)}
 ${[[530,65,.8],[361,703,1],[113,552,.74],[1406,625,.78],[834,731,.79]].map(t=>spark(...t)).join('')}
 </svg>`;
});
