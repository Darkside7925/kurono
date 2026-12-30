(function(){
  function path(pts, r){
    let d = 'M' + pts[0][0] + ' ' + pts[0][1];
    for (let i = 1; i < pts.length - 1; i++){
      const [ax,ay] = pts[i-1], [bx,by] = pts[i], [cx,cy] = pts[i+1];
      const l1 = Math.hypot(bx-ax, by-ay), l2 = Math.hypot(cx-bx, cy-by), k1 = Math.min(r, l1/2)/l1, k2 = Math.min(r, l2/2)/l2;
      d += 'L' + (bx+(ax-bx)*k1) + ' ' + (by+(ay-by)*k1) + 'Q' + bx + ' ' + by + ' ' + (bx+(cx-bx)*k2) + ' ' + (by+(cy-by)*k2);
    }
    return d + 'L' + pts[pts.length-1][0] + ' ' + pts[pts.length-1][1];
  }
  const LINES = [
    ['#E4322B', [[-20,190],[250,190],[390,330],[800,330],[950,180],[1460,180]]],
    ['#0A63D6', [[170,-20],[170,420],[370,620],[370,760],[520,910]]],
    ['#FFC400', [[-20,720],[250,720],[470,500],[1000,500],[1190,690],[1460,690]]],
    ['#0C9461', [[560,-20],[560,150],[690,280],[690,640],[850,800],[1460,800]]],
    ['#8A45BC', [[1460,330],[1250,330],[1120,460],[1120,910]]],
    ['#F26A1B', [[-20,480],[90,480],[220,610],[640,610],[900,870],[900,910]]]
  ];
  const STOPS = [
    [250,190,'Kernel'],[170,330,'Heap'],[560,330,'Scheduler',1],[800,330,'Syscall'],[1050,180,'Compositor'],
    [370,690,'Paging'],[690,430,'Futex'],[690,500,'Vsync',1],[260,610,'Drivers'],[470,500,'Network'],
    [1000,500,'Toolkit'],[1190,690,'Settings'],[1120,540,'Audio'],[850,800,'Boot'],[1200,385,'Files'],[560,110,'Init'],[170,480,'Memory',1],[1230,800,'Userland']
  ];
  KWALL('signal', (mode) => {
    const dk = mode === 'dark', paper = dk ? '#131316' : '#F2EFE6', ink = dk ? '#F2EFE6' : '#111114', water = dk ? '#16222E' : '#CFE3EC';
    let s = `<svg viewBox="0 0 1440 900" preserveAspectRatio="xMidYMid slice"><rect width="1440" height="900" fill="${paper}"/>`;
    s += `<path d="${path([[-20,850],[190,850],[330,760],[760,760],[880,640],[1060,640],[1300,420],[1460,420]],70)}" fill="none" stroke="${water}" stroke-width="54" stroke-linejoin="round"/>`;
    for (const [c, p] of LINES) s += `<path d="${path(p,46)}" fill="none" stroke="${c}" stroke-width="16" stroke-linejoin="round" opacity="${dk?.9:1}"/>`;
    for (const [x,y,n,big] of STOPS){
      s += big ? `<rect x="${x-13}" y="${y-21}" width="26" height="42" rx="13" fill="${paper}" stroke="${ink}" stroke-width="5"/>`
               : `<circle cx="${x}" cy="${y}" r="9" fill="${paper}" stroke="${ink}" stroke-width="4"/>`;
      s += `<text x="${x+20}" y="${y-17}" font-family="RHD,sans-serif" font-weight="700" font-size="15" fill="${ink}" letter-spacing=".06em" paint-order="stroke" stroke="${paper}" stroke-width="5">${n.toUpperCase()}</text>`;
    }
    return s + '</svg>';
  });
})();
