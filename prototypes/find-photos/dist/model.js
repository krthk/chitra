export const defaults = () => ({type:'all',favorite:false,album:'all',library:'all',start:'',end:'',duration:'any',noAlbum:false,noScreenshots:false,sort:'captured-desc'});
export const media = ['photo','video','live','screenshot'];
const pictures = ['coast','forest','mountain','desert','lake','road','flowers','sea','city','snow','woods','beach','cliff','valley','waterfall','dunes'];
const titles = ['Salt in the air','The long way home','Above the clouds','An afternoon nowhere','Still water','A good detour','In bloom','Blue, all the way','Between buildings','Quiet morning','Under the canopy','Last light','Edge of the world','A little further','Falling water','Lines in the sand'];
export const assets = Array.from({length:48}, (_,i) => {
 const image=pictures[i%16]; const type=media[i%4];
 // Include a summer still: the regular media/month pattern otherwise has none.
 const captured=i===28?'2025-07-04':`${2024+Math.floor(i/24)}-${String(i%12+1).padStart(2,'0')}-${String(i%25+1).padStart(2,'0')}`;
 return {id:`demo-${String(i+1).padStart(2,'0')}`,title:titles[i%16],image:`assets/${image}.jpg`,type,captured,added:i%9===0?'2026-12-10':captured,favorite:i%3===0,library:i%5===0?'shared':'personal',album:i%7===0?'': ['Coast days','Into the green','Little escapes'][i%3],duration:type==='video'?[12,24,45,90,125,8][Math.floor(i/4)%6]:null};
});
export function filterAssets(items,s) {
 return items.filter(a => (s.type==='all'||a.type===s.type) && (!s.favorite||a.favorite) && (s.album==='all'||a.album===s.album) && (s.library==='all'||a.library===s.library) && (!s.start||a.captured>=s.start) && (!s.end||a.captured<=s.end) && (!s.noAlbum||!a.album) && (!s.noScreenshots||a.type!=='screenshot') && (s.duration==='any'||a.type==='video' && (s.duration==='short'?a.duration<30:a.duration>=30)) && (!s.sort.startsWith('duration')||a.type==='video')).sort((a,b)=>{
  const [key,order]=s.sort.split('-'); const x=key==='duration'?a.duration:a[key]; const y=key==='duration'?b.duration:b[key];
  return (x<y?-1:x>y?1:0)*(order==='asc'?1:-1)||a.id.localeCompare(b.id);
 });
}
