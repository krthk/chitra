export const defaults = () => ({type:'all',favorite:false,album:'all',library:'all',start:'',end:'',duration:'any',noAlbum:false,noScreenshots:false,sort:'captured-desc'});
export const media = ['photo','video','live','screenshot'];
const pictures = ['coast','forest','mountain','desert','lake','road','flowers','sea','city','snow','woods','beach','cliff','valley','waterfall','dunes'];
const titles = ['Salt in the air','The long way home','Above the clouds','An afternoon nowhere','Still water','A good detour','In bloom','Blue, all the way','Between buildings','Quiet morning','Under the canopy','Last light','Edge of the world','A little further','Falling water','Lines in the sand'];
export const assets = Array.from({length:48}, (_,i) => {
 const image=pictures[i%16]; const type=media[i%4];
 const captured=`${2024+Math.floor(i/24)}-${String(i%12+1).padStart(2,'0')}-${String(i%25+1).padStart(2,'0')}`;
 return {id:`demo-${String(i+1).padStart(2,'0')}`,title:titles[i%16],image:`assets/${image}.jpg`,type,captured,added:i%9===0?'2026-12-10':captured,favorite:i%3===0,library:i%5===0?'shared':'personal',album:i%7===0?'': ['Coast days','Into the green','Little escapes'][i%3],duration:type==='video'?[12,24,45,90,125,8][Math.floor(i/4)%6]:null};
});
export function filterAssets(items,s) {
 return items.filter(a => (s.type==='all'||a.type===s.type) && (!s.favorite||a.favorite) && (s.album==='all'||a.album===s.album) && (s.library==='all'||a.library===s.library) && (!s.start||a.captured>=s.start) && (!s.end||a.captured<=s.end) && (!s.noAlbum||!a.album) && (!s.noScreenshots||a.type!=='screenshot') && (s.duration==='any'||a.type==='video' && (s.duration==='short'?a.duration<30:a.duration>=30)) && (!s.sort.startsWith('duration')||a.type==='video')).sort((a,b)=>{
  const [key,order]=s.sort.split('-'); const x=key==='duration'?a.duration:a[key]; const y=key==='duration'?b.duration:b[key];
  return (x<y?-1:x>y?1:0)*(order==='asc'?1:-1)||a.id.localeCompare(b.id);
 });
}
export function parseQuery(q) {
 const next=defaults(); const tokens=q.match(/(?:[^\s"]+|"[^"]*")+/g)||[];
 for(const raw of tokens){const t=raw.toLowerCase();
  if(t==='is:fav') next.favorite=true;
  else if(['is:photo','is:video','is:live','is:screenshot'].includes(t)) {if(next.type!=='all')throw Error('Choose one media type per query.');next.type=t.slice(3);}
  else if(/^20\d{2}$/.test(t)){next.start=t+'-01-01';next.end=t+'-12-31';}
  else if(t==='library:shared'||t==='library:personal')next.library=t.slice(8);
  else if(t==='under:30s'){next.duration='short';next.type='video';}
  else if(t==='sort:added')next.sort='added-desc';
  else if(t==='sort:oldest')next.sort='captured-asc';
  else if(t==='sort:newest')next.sort='captured-desc';
  else if(t==='sort:added-oldest')next.sort='added-asc';
  else if(t==='sort:longest'){next.sort='duration-desc';next.type='video';}
  else if(t==='sort:shortest'){next.sort='duration-asc';next.type='video';}
  else if(t==='over:30s'){next.duration='long';next.type='video';}
  else if(t==='no:album')next.noAlbum=true;
  else if(t==='no:screenshots')next.noScreenshots=true;
  else if(/^after:\d{4}-\d{2}-\d{2}$/.test(t))next.start=t.slice(6);
  else if(/^before:\d{4}-\d{2}-\d{2}$/.test(t))next.end=t.slice(7);
  else if(t.startsWith('in:')){const album=raw.slice(3).replaceAll('"','');const match=['Coast days','Into the green','Little escapes'].find(a=>a.toLowerCase()===album.toLowerCase());if(!match)throw Error('Unknown album. Try in:"Coast days".');next.album=match;}
  else throw Error(`“${raw}” is not supported. Try is:video, is:fav, 2025, under:30s, library:shared, sort:added or in:"Coast days".`);
 } return next;
}
export function queryFor(s){
 const year=s.start&&s.start.slice(0,4)===s.end.slice(0,4)&&s.start.endsWith('01-01')&&s.end.endsWith('12-31');
 const sort={'added-desc':'added','added-asc':'added-oldest','captured-asc':'oldest','duration-asc':'shortest','duration-desc':'longest'}[s.sort];
 return [s.type!=='all'?'is:'+s.type:'',s.favorite?'is:fav':'',year?s.start.slice(0,4):[s.start?'after:'+s.start:'',s.end?'before:'+s.end:''].filter(Boolean).join(' '),s.album!=='all'?`in:"${s.album}"`:'',s.library!=='all'?'library:'+s.library:'',s.duration==='short'?'under:30s':s.duration==='long'?'over:30s':'',s.noAlbum?'no:album':'',s.noScreenshots?'no:screenshots':'',sort?'sort:'+sort:''].filter(Boolean).join(' ');
}
