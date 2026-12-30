(function(){
function landscape(day,W,H) {
  const canvas=document.createElement('canvas');
  canvas.width=W; canvas.height=H;
  const c=canvas.getContext('2d'); c.scale(W/1440,H/900);
  let seed=32;
  const rand=()=>((seed=Math.imul(1664525,seed)+1013904223>>>0)/4294967296);
  const ramp=(a,colors)=>{colors.forEach((x,i)=>a.addColorStop(i/(colors.length-1),x));return a};
  const box=fill=>{c.fillStyle=fill;c.fillRect(0,0,1440,900)};
  box(ramp(c.createLinearGradient(0,0,0,490),day?['#81b4cf','#b7d6de','#f4e1c4','#fff6cb']:['#0b1b30','#204159','#557789','#dba780']));
  box(ramp(c.createRadialGradient(1150,360,0,1150,360,530),day?['#fff6b9','#ffd49a60','#ffcfa000']:['#ffcf8c','#f9a17470','#ff9d6700']));
  function dot(x,y,r,col){c.fillStyle=col;c.beginPath();c.arc(x,y,r,0,Math.PI*2);c.fill()}
  if(!day)for(let i=0;i<210;i++) dot(rand()*1440,rand()*255,rand()*.85+.25,'rgba(255,246,217,'+(rand()*.7+.1)+')');
  dot(1150,322,32,day?'#fffef1':'#fff2c7');
  for(let i=0;i<30;i++){
    let x=rand()*1440,y=260+rand()*135,w=rand()*230;
    c.fillStyle='#ffebc21c'; c.beginPath();c.moveTo(x-w,y);c.lineTo(x,y-rand()*4);c.lineTo(x+w/2,y);c.fill();
  }
  const layers=[
   [372,340,359,293,367,335,380,410,377,331,392,355,382,331,358,371,320,348,289],
   [350,386,390,414,367,379,410,365,420,468,432,457,423,410,435,412,368,403,361],
   [391,382,429,419,461,438,489,448,470,513,473,502,490,469,454,432,464,428,398],
   [455,493,488,542,522,518,555,517,550,536,572,540,555,516,535,539,516,496,455],
   [518,540,565,609,598,645,627,611,596,624,638,650,620,578,567,520,554,564,535],
   [571,622,645,677,711,693,680,701,681,640,667,633,652,691,645,598,607,613,575],
   [725,710,731,719,754,750,775,755,725,727,748,712,688,706,731,704,692,655,625],
   [754,785,797,820,832,832,810,796,807,833,815,807,798,749,765,744,723,697,720]];
  const colors=day?['#d4b6a2','#b88979','#a57768','#866a68','#586679','#42586c','#253f51','#182f41']:['#b48a76','#875d58','#614952','#414052','#30384a','#1a2d3c','#10232f','#081822'];
  layers.forEach((ys,n)=>{
    const pts=[[0,ys[0]]];
    function edge(x,a,X,b,m){if(X-x<2){pts.push([X,b]);return}
      const y=(a+b)/2+(rand()-.5)*m,mid=(x+X)/2;
      edge(x,a,mid,y,m*.57);edge(mid,y,X,b,m*.57)}
    for(let i=1;i<ys.length;i++)edge(80*(i-1),ys[i-1],80*i,ys[i],n<3?33:17);
    c.save();c.beginPath();for(const [x,y] of pts)c.lineTo(x,y);
    c.lineTo(1440,900);c.lineTo(0,900);c.closePath();c.clip();
    const top=Math.min(...ys);
    box(ramp(c.createLinearGradient(0,top,0,top+170),[colors[n],n<4?(day?'#f2c8a8':'#d69474'):n<6?(day?'#9ab4ba':'#456371'):colors[n]]));
    if(n<5)box(ramp(c.createRadialGradient(1150,330,10,1150,330,390),['#ffdb89d0','#fcac684a','#ffc18000']));
    c.restore();
    if(n>=5)for(let [x,y] of pts){
      let h=(rand()**3*.88+.12)*[4,10,25][n-5];c.fillStyle=colors[n];
      c.beginPath();c.moveTo(x,y-h);c.lineTo(x-h*.17,y+2);c.lineTo(x+h*.17,y+2);c.fill();
    }
  });
  const p=c.getImageData(0,0,W,H);
  for(let i=0;i<p.data.length;i+=4){let v=(rand()-.5)*5;for(let j=i;j<i+3;j++)p.data[j]+=v}
  c.putImageData(p,0,0);
  return canvas;
}

const cache={};
KWALL('ink',(mode)=>{cache[mode]=cache[mode]||landscape(mode==='light',1440,900);
  return cache[mode];});
})();
