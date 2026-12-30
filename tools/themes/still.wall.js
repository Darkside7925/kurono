(function(){
const cache={};
function paint(mode){
  const W=1440,H=900,dk=mode==='dark';
  const cv=document.createElement('canvas');cv.width=W;cv.height=H;
  const c=cv.getContext('2d');
  let s=19;const R=()=>((s=(Math.imul(s,48271)>>>0)%2147483647)/2147483647);
  const g=c.createLinearGradient(0,0,W*.4,H);
  g.addColorStop(0,dk?'#1D1F1C':'#E8E4DA');g.addColorStop(1,dk?'#111310':'#DAD5C8');
  c.fillStyle=g;c.fillRect(0,0,W,H);
  const lo=dk?'rgba(0,0,0,.42)':'rgba(96,84,60,.12)', hi=dk?'rgba(214,220,205,.095)':'rgba(255,255,252,.55)';
  const GAP=18;
  function groove(path){
    c.lineCap='round';
    c.strokeStyle=lo;c.lineWidth=4.5;c.beginPath();path(0);c.stroke();
    c.strokeStyle=hi;c.lineWidth=2.5;c.beginPath();path(3.6);c.stroke();
  }
  const st=[[232,736,72,6],[1236,226,54,7],[1326,818,28,3]];
  const rad=q=>q[2]+14+q[3]*GAP;
  c.save();c.beginPath();c.rect(0,0,W,H);
  for(const q of st){c.moveTo(q[0]+rad(q),q[1]);c.arc(q[0],q[1],rad(q),0,7)}
  c.clip('evenodd');
  for(let y=-20;y<H+30;y+=GAP)groove(o=>{for(let x=-10;x<=W+10;x+=12){const yy=y+o+Math.sin(x/420+1.3)*14*(y/H);x<0?c.moveTo(x,yy):c.lineTo(x,yy)}});
  c.restore();
  for(const q of st)for(let i=0;i<q[3];i++){const r=q[2]+22+i*GAP;groove(o=>{c.arc(q[0],q[1]+o,r,0,7)})}
  const p=c.getImageData(0,0,W,H),d=p.data;
  for(let i=0;i<d.length;i+=4){let v=(R()-.5)*13;if(R()<.012)v+=(R()-.5)*44;d[i]+=v;d[i+1]+=v;d[i+2]+=v}
  c.putImageData(p,0,0);
  function blob(x,y,rx,ry,rough){
    const n=11,pts=[];for(let i=0;i<n;i++){const a=i/n*6.283,k=1+(R()-.5)*rough;pts.push([x+Math.cos(a)*rx*k,y+Math.sin(a)*ry*k])}
    c.beginPath();const m=(i)=>[(pts[i%n][0]+pts[(i+1)%n][0])/2,(pts[i%n][1]+pts[(i+1)%n][1])/2];
    let a=m(n-1);c.moveTo(a[0],a[1]);for(let i=0;i<n;i++){const b=m(i);c.quadraticCurveTo(pts[i][0],pts[i][1],b[0],b[1])}c.closePath();
  }
  for(const [x,y,r] of st){
    c.save();c.filter='blur(13px)';c.fillStyle=dk?'rgba(0,0,0,.7)':'rgba(70,60,42,.34)';blob(x+r*.42,y+r*.34,r*1.1,r*.7,.1);c.fill();c.restore();
    const state=s;
    const gr=c.createRadialGradient(x-r*.4,y-r*.55,r*.1,x,y,r*1.35);
    gr.addColorStop(0,dk?'#5C6158':'#8F8D84');gr.addColorStop(.55,dk?'#343831':'#5D5B54');gr.addColorStop(1,dk?'#1B1E19':'#37362F');
    c.fillStyle=gr;blob(x,y-r*.06,r,r*.74,.3);c.fill();
    c.save();c.clip();
    for(let i=0;i<r*14;i++){c.fillStyle=R()<.5?'rgba(255,255,245,.10)':'rgba(0,0,0,.16)';c.fillRect(x+(R()-.5)*r*2,y+(R()-.5)*r*1.6,1.4,1.4)}
    for(let i=0;i<r*16;i++){const a=R()*1.9+.5,k=.62+R()*.45;c.fillStyle=['rgba(104,116,66,.75)','rgba(130,138,80,.6)','rgba(76,90,50,.7)'][i%3];c.beginPath();c.arc(x+Math.cos(a)*r*k,y+Math.sin(a)*r*.7*k,R()*1.9+.5,0,7);c.fill()}
    c.restore();
  }
  return cv;
}
KWALL('still',(mode)=>{cache[mode]=cache[mode]||paint(mode);
  return cache[mode];});
})();
