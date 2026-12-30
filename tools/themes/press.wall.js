(function(){
const cache={};
function paint(mode){
  const W=1440,H=900,dk=mode==='dark';
  const cv=document.createElement('canvas');cv.width=W;cv.height=H;
  const c=cv.getContext('2d');
  let s=71;const R=()=>((s=(Math.imul(s,48271)>>>0)%2147483647)/2147483647);
  const paper=dk?'#17141B':'#F1E8D3', red=dk?'#C9472C':'#EC6A4C', blue=dk?'#2D3F8F':'#4A66B8', yel=dk?'#8A6A22':'#F0B94A';
  c.fillStyle=paper;c.fillRect(0,0,W,H);
  const ink=()=>{c.globalCompositeOperation=dk?'screen':'multiply'};
  function tone(path,col,f,pitch,ang){
    c.save();ink();c.beginPath();path();c.clip();c.fillStyle=col;
    const ca=Math.cos(ang),sa=Math.sin(ang);
    for(let v=-1500;v<1800;v+=pitch)for(let u=-200;u<2200;u+=pitch){
      const x=u*ca-v*sa,y=u*sa+v*ca; if(x<-pitch||y<-pitch||x>W+pitch||y>H+pitch)continue;
      const k=Math.max(0,Math.min(1,f(x,y))); if(k<=.02)continue;
      c.beginPath();c.arc(x,y,pitch*.72*Math.sqrt(k),0,7);c.fill();
    }
    c.restore();
  }
  const solid=(path,col)=>{c.save();ink();c.fillStyle=col;c.beginPath();path();c.fill();c.restore()};
  tone(()=>c.rect(0,0,W,540),blue,(x,y)=>(1-y/500)*.34,8,.26);
  const knock=path=>{c.save();c.globalCompositeOperation='source-over';c.fillStyle=paper;c.beginPath();path();c.fill();c.restore()};
  const sun=(x,y)=>()=>c.arc(x,y,208,0,7);
  knock(sun(1150,300));solid(sun(1147,305),yel);
  c.save();c.fillStyle=red;c.beginPath();sun(1154,297)();c.fill();c.restore();
  tone(sun(1154,297),blue,(x,y)=>(y-330)/420,9,.26);
  const hill=(y0,a,b,ph)=>()=>{c.moveTo(-20,H+20);for(let x=-20;x<=W+20;x+=8)c.lineTo(x,y0+Math.sin(x/a+ph)*b+Math.sin(x/(a*.43)+ph*2)*b*.34);c.lineTo(W+20,H+20);c.closePath()};
  knock(hill(560,230,62,1.2));
  tone(hill(560,230,62,1.2),red,(x,y)=>.16+(y-500)/420,10,1.31);
  knock(hill(668,310,74,4.1));
  solid(hill(668,310,74,4.1),blue);
  tone(hill(668,310,74,4.1),red,(x,y)=>(y-720)/520,11,.78);
  knock(hill(806,190,38,.6));
  solid(hill(806,190,38,.6),red);
  tone(hill(806,190,38,.6),yel,(x,y)=>(y-790)/200,9,.26);
  c.save();c.beginPath();hill(668,310,74,4.1)();c.clip();c.strokeStyle=paper;c.lineWidth=2.4;
  for(let i=1;i<6;i++){c.beginPath();for(let x=-20;x<=W+20;x+=8){const y=668+i*24+Math.sin(x/310+4.1+i*.13)*(74-i*7)+Math.sin(x/133+8.2)*(25-i*3);x<0?c.moveTo(x,y):c.lineTo(x,y)}c.stroke()}
  c.restore();
  c.strokeStyle=dk?'#8D85A0':'#1D275C';c.lineWidth=1;
  for(const [x,y] of [[30,62],[1410,842]]){c.beginPath();c.arc(x,y,7,0,7);c.moveTo(x-12,y);c.lineTo(x+12,y);c.moveTo(x,y-12);c.lineTo(x,y+12);c.stroke()}
  [red,blue,yel,dk?'#F1E8D3':'#1D275C'].forEach((col,i)=>{c.fillStyle=col;c.fillRect(32+i*24,862,24,10)});
  const p=c.getImageData(0,0,W,H),d=p.data;
  for(let i=0;i<d.length;i+=4){let v=(R()-.5)*16;if(R()<.004)v+=dk?26:-30;d[i]+=v;d[i+1]+=v;d[i+2]+=v}
  c.putImageData(p,0,0);
  return cv;
}
KWALL('press',(mode)=>{cache[mode]=cache[mode]||paint(mode);
  return cache[mode];});
})();
