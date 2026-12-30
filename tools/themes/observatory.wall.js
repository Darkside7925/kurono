
KWALL('observatory',mode=>{
 const dark=mode==='dark';
 const [sky,glow,grid,gold,star,teal,shadow]=dark?
 ['#050f23','#123852','#709eae','#E8BD79','#fff0cd','#7adbde','#0a192e']:
 ['#ebe5d5','#fcf4da','#497086','#92541c','#304b62','#135869','#294659'];
 const count=(n,fn)=>Array.from({length:n},(_,i)=>fn(i)).join('');
 const xy=(r,deg)=>[Math.cos(deg*Math.PI/180)*r,Math.sin(deg*Math.PI/180)*r].map(v=>v.toFixed(2));
 const circle=(r,color,alpha=1,width=1)=>`<circle r="${r}" fill="none" stroke="${color}" opacity="${alpha}" stroke-width="${width}"/>`;
 const disk=(x,y,r,color,o=1)=>`<circle cx="${x}" cy="${y}" r="${r}" fill="${color}" opacity="${o}"/>`;
 const line=(a,b,c=grid,o=.5,w=1)=>`<path d="M${a.join(' ')}L${b.join(' ')}" stroke="${c}" opacity="${o}" stroke-width="${w}"/>`;
 const label=(x,y,t,c=gold,s=13)=>`<text x="${x}" y="${y}" text-anchor="middle" font-family="DJM,monospace" fill="${c}" font-size="${s}" letter-spacing="2">${t}</text>`;
 const spark=(x,y,s)=>`<path transform="translate(${x} ${y}) scale(${s})" fill="${star}" d="M0-10L1.4-1.4L8 0L1.4 1.4L0 10L-1.4 1.4L-8 0L-1.4-1.4Z"/>`;
 const figure=(name,x,y,pts)=>`<g transform="translate(${x} ${y})"><polyline fill="none" stroke="${teal}" stroke-width="1.2" opacity=".68" points="${pts.join(' ')}"/>${pts.map(([x,y],i)=>i%3===0?spark(x,y,.86):disk(x,y,2.5,star)).join('')}${label(0,82,name,teal)}</g>`;
 let seed=334;
 const rand=()=>((seed=Math.imul(seed,1664525)+1013904223>>>0)/4294967296);
 const points=Array.from({length:12},()=>[]);
 for(let i=0;i<750;i++){
   const x=Math.floor(rand()*1440),y=Math.floor(rand()*900),size=rand()**5,lum=rand();
   points[3*Math.floor(4*lum)+(size<.22?0:size<.63?1:2)].push(`M${x} ${y}h.01`);
 }
 const stars=points.map((p,i)=>`<path d="${p.join('')}" stroke="${star}" stroke-linecap="round" stroke-width="${[1.05,1.94,3.05][i%3]}" opacity="${[.3,.5,.7,.9][Math.floor(i/3)]}"/>`).join('');
 const moon=`${disk(0,0,117,shadow)}${circle(117,gold,.95,1.5)}
 <g clip-path="url(#orb)">
 ${count(35,i=>`<ellipse fill="none" stroke="${grid}" opacity=".25" cx="${i*3-66}" rx="116" ry="122"/>`)}
 <g clip-path="url(#lit)">
 <rect x="-120" y="-120" width="240" height="240" fill="url(#brass)"/>
 ${count(62,i=>`<path d="M-133 ${i*4-124}q126 26 266 0" fill="none" stroke="#864827" opacity=".30" stroke-width="1.25"/>`)}
 ${count(67,i=>{const x=Math.round(rand()*210-105),y=Math.round(rand()*200-100),r=Math.round(1+rand()**3*15);
 return disk(x-1,y+2,r,'#ffedb8',.6)+disk(x,y,r,'#a96839',.5)+disk(x+1,y+1,r*.8,'#ffd181',.5)})}
 </g></g>`;
 return `<svg viewBox="0 0 1440 900" preserveAspectRatio="xMidYMid slice">
 <defs><radialGradient id="sky" cx="74%" cy="28%" r="78%"><stop stop-color="${glow}"/><stop offset="1" stop-color="${sky}"/></radialGradient>
 <linearGradient id="brass" x1="0" x2="1" y1="0" y2="1"><stop stop-color="#ffedbc"/><stop offset=".56" stop-color="#f1b75b"/><stop offset="1" stop-color="#ae642c"/></linearGradient>
 <clipPath id="orb"><circle r="117"/></clipPath><clipPath id="lit"><path d="M0-117A117 117 0 1 0 0 117A57 117 0 0 1 0-117Z"/></clipPath></defs>
 <rect width="1440" height="900" fill="url(#sky)"/>
 <g transform="translate(1090 227)">
 ${count(11,i=>circle(255+i*93,grid,.24,.8))}
 ${count(36,i=>line(xy(245,i*10),xy(1260,i*10),grid,.18,.8))}
 </g>
 ${stars}
 <g transform="translate(1090 227)">
 <g transform="rotate(-19)"><ellipse rx="688" ry="177" stroke="${gold}" stroke-width="1" fill="none" opacity=".72"/>
 <ellipse rx="680" ry="172" stroke="${gold}" stroke-width=".6" fill="none" opacity=".47"/>
 ${disk(-554,105,8,gold)+disk(310,-158,5,gold)}</g>
 ${circle(211,gold,.9,1.5)+circle(206,gold,.8,.75)+circle(185,gold,.8,1)+circle(153,gold,.7)+circle(137,teal,.35)}
 ${count(3,j=>`<path d="${count(180,i=>(i%15===0?2:i%5===0?1:0)===j?'M'+xy([198,191,185][j],i*2)+'L'+xy(205,i*2):'')}" stroke="${gold}" stroke-width="${j===2?2:1}" opacity="${j?1:.7}"/>`)}
 ${count(12,i=>{const [x,y]=xy(169,i*30-90);return label(x,+y+4,String(i*2).padStart(2,'0'),gold,13)})}
 ${count(4,i=>`<g transform="rotate(${i*90})"><path d="M-6-220H6L0-207Z" fill="${gold}"/>${line([0,-196],[0,-122],gold)}</g>`)}
 <circle class="dial-face" r="120" fill="none"/><g class="lunar-phase"><g transform="rotate(-29)">${moon}</g>
 ${spark(58,-26,1.25)+spark(28,55,.62)+spark(14,-42,.4)}</g>
 </g>
 ${figure('CASSIOPEIA',271,746,[[-128,-35],[-69,17],[-28,-38],[34,23],[98,-8]])}
 ${figure('LYRA',1222,745,[[-54,-72],[-13,-47],[16,9],[82,34],[54,-23],[-13,-47]])}
 ${figure('CYGNUS',602,210,[[-135,51],[-45,28],[8,2],[42,40],[8,2],[-21,-60],[8,2],[79,-22],[139,-41]])}
 ${figure('CORONA',86,370,[[-74,-33],[-62,9],[-17,31],[27,21],[47,1],[69,-45]])}
 ${[[44,712],[440,661],[957,772],[713,78],[835,373],[1325,387],[828,756],[1324,653],[403,65],[86,150],[559,816]].map(([x,y],i)=>spark(x,y,i%2?.84:1.3)).join('')}
 </svg>`;
});
