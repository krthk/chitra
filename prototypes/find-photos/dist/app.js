import {assets,defaults,filterAssets,parseQuery,queryFor} from './model.js';
let state=defaults(),concept='lens';
const $=s=>document.querySelector(s), $$=s=>[...document.querySelectorAll(s)];
const names={all:'Everything',photo:'Photos',video:'Videos',live:'Live Photos',screenshot:'Screenshots'};
const sorts={'captured-desc':'Captured · newest','captured-asc':'Captured · oldest','added-desc':'Added · newest','added-asc':'Added · oldest','duration-desc':'Videos · longest','duration-asc':'Videos · shortest'};
const escape=s=>String(s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
const date=s=>new Date(s+'T12:00:00Z').toLocaleDateString('en-US',{month:'short',day:'numeric',year:'numeric',timeZone:'UTC'});
const duration=n=>`${Math.floor(n/60)}:${String(n%60).padStart(2,'0')}`;
const monthDate=(i,last=false)=>{let y=2024+Math.floor(i/12),m=i%12+1;return `${y}-${String(m).padStart(2,'0')}-${last?new Date(Date.UTC(y,m,0)).getUTCDate():'01'}`;};
function pill(label,attr,active){return `<button class="pill" ${attr} aria-pressed="${active}">${label}</button>`;}
function mediaPills(){return `<div class="layer-row">${['all','photo','video'].map(t=>pill(names[t],`data-type="${t}"`,state.type===t)).join('')}${pill('♡ Favorites','data-favorite',state.favorite)}</div>`;}
function renderSurface(){
 if(concept==='lens'){
 const images={all:'coast',photo:'mountain',video:'sea',live:'flowers',screenshot:'screenshot'};
 $('#concept-surface').innerHTML=`<div class="lens-dock">${Object.keys(names).map(t=>`<button class="lens" data-type="${t}" aria-pressed="${state.type===t}" style="--cover:url('assets/${images[t]}.${t==='screenshot'?'svg':'jpg'}')"><span><strong>${names[t]}</strong><small>${filterAssets(assets,{...state,type:t,sort:state.sort.startsWith('duration')?'captured-desc':state.sort}).length} items</small></span></button>`).join('')}</div><div class="layer-row">${pill('♡ Favorites','data-favorite',state.favorite)}<span class="hint">Choose a lens. Layer on what matters.</span><label style="margin-left:auto" for="lens-year">Year <select id="lens-year" aria-label="Capture year"><option value="all">Any time</option><option value="2024" ${state.start==='2024-01-01'&&state.end==='2024-12-31'?'selected':''}>2024</option><option value="2025" ${state.start==='2025-01-01'&&state.end==='2025-12-31'?'selected':''}>2025</option></select></label></div>`;
 } else if(concept==='time'){
 let start=state.start?Math.max(0,Math.min(23,(Number(state.start.slice(0,4))-2024)*12+Number(state.start.slice(5,7))-1)):0;
 let end=state.end?Math.max(0,Math.min(23,(Number(state.end.slice(0,4))-2024)*12+Number(state.end.slice(5,7))-1)):23;
 let base=filterAssets(assets,{...state,start:'',end:''}),bins=Array.from({length:24},(_,i)=>base.filter(a=>a.captured.startsWith(monthDate(i).slice(0,7))).length);
 $('#concept-surface').innerHTML=`<div class="time-surface"><div class="time-header"><strong>Find your window.</strong><div class="time-year-buttons">${pill('2024','data-year="2024"',start===0&&end===11)}${pill('2025','data-year="2025"',start===12&&end===23)}${pill('All time','data-year="all"',!state.start&&!state.end)}</div></div><div class="histogram" aria-label="Assets by capture month">${bins.map((n,i)=>`<button class="bar ${i>=start&&i<=end?'in-range':''}" data-month="${i}" aria-label="${new Date(monthDate(i)+'T12:00:00Z').toLocaleDateString('en-US',{month:'long',year:'numeric',timeZone:'UTC'})}: ${n} items" title="${monthDate(i).slice(0,7)} · ${n} items" style="height:${12+n*17}px"></button>`).join('')}</div><div class="time-labels"><span>JAN 2024</span><span>JUL</span><span>JAN 2025</span><span>DEC</span></div><div class="range-inputs"><input id="range-start" aria-label="First capture month" type="range" min="0" max="23" value="${start}"><input id="range-end" aria-label="Last capture month" type="range" min="0" max="23" value="${end}"></div><div class="time-bottom"><div class="date-inputs"><label>From <input type="date" id="date-start" value="${state.start||'2024-01-01'}" aria-label="Captured on or after"></label><label>To <input type="date" id="date-end" value="${state.end||'2025-12-31'}" aria-label="Captured on or before"></label></div><label>Drag either handle · dates are inclusive</label></div></div>${mediaPills()}`;
 } else {
 let year=state.start&&state.start.endsWith('01-01')&&state.end===state.start.slice(0,4)+'-12-31'?state.start.slice(0,4):'all';
 $('#concept-surface').innerHTML=`<div class="recipe-sentence">Show me <select id="recipe-type" aria-label="Media type">${Object.entries(names).map(([v,n])=>`<option value="${v}" ${state.type===v?'selected':''}>${n.toLowerCase()}</option>`).join('')}</select><br>from <select id="recipe-year" aria-label="Capture year"><option value="all">${state.start&&year==='all'?'a custom range':'any time'}</option><option ${year==='2024'?'selected':''}>2024</option><option ${year==='2025'?'selected':''}>2025</option></select> in <select id="recipe-album" aria-label="Album"><option value="all">my library</option>${['Coast days','Into the green','Little escapes'].map(a=>`<option ${state.album===a?'selected':''}>${a}</option>`).join('')}</select>.</div><div class="layer-row">${pill('♡ Only favorites','data-favorite',state.favorite)}<span class="hint">Or build it with your keyboard.</span></div><form class="query-form" id="query-form"><input type="text" id="query" aria-label="Filter query" autocomplete="off" spellcheck="false" placeholder="is:video is:fav 2025" value="${escape(queryFor(state))}"><button type="submit">Find photos</button></form><p class="query-help">Press / to type · Try is:video, is:fav, 2025, library:shared, under:30s, sort:added</p><p id="query-error" class="query-error" role="alert" hidden></p>`;
 }
}
function renderResults(){
 const result=filterAssets(assets,state);
 $('#result-count').textContent=`${result.length} ${result.length===1?'item':'items'}`;
 $('#result-description').textContent=state.start||state.end?'in your capture-date window':'a little closer to what you had in mind';
 $('#scope-title').textContent=state.album==='all'?'All photos':state.album;
 $('#sort-label').textContent=sorts[state.sort];
 $('#order-note').textContent=(state.sort.startsWith('added')?'DATE ADDED':state.sort.startsWith('duration')?'VIDEO LENGTH':'CAPTURE DATE')+(state.sort.endsWith('asc')?' ↑':' ↓');
 $('#grid').innerHTML=result.map(a=>`<button class="photo" data-id="${a.id}" aria-label="${escape(`${a.title}, ${names[a.type]}, captured ${date(a.captured)}${a.favorite?', favorite':''}`)}"><img src="${a.type==='screenshot'?'assets/screenshot.svg':a.image}" alt="${escape(a.title)}" loading="lazy" width="360" height="320">${a.favorite?'<span class="heart" aria-hidden="true">♥</span>':''}<span class="photo-date">${date(state.sort.startsWith('added')?a.added:a.captured)}</span><span class="media-badge">${a.type==='video'?'▶ '+duration(a.duration):a.type==='live'?'◉ LIVE':a.type==='screenshot'?'▣ SCREEN':''}</span></button>`).join('');
 $('#empty').hidden=result.length>0;$('#grid').hidden=result.length===0;
 $('#fixture-note').textContent='48 DEMO ASSETS · 2024–2025';
 $('#all-count').textContent=assets.length;
 $$('.side[data-album]').forEach(b=>b.classList.toggle('active',b.dataset.album===state.album));
 $('#side-favorites').classList.toggle('active',state.favorite);$('#side-recent').classList.toggle('active',state.sort.startsWith('added'));
 const chips=[];const add=(label,key)=>chips.push(`<button class="chip" data-clear="${key}" aria-label="Remove ${escape(label)}">${escape(label)}<span aria-hidden="true">×</span></button>`);
 if(state.type!=='all')add(names[state.type],'type');
 if(state.favorite)add('Favorites','favorite');
 if(state.start||state.end)add(`${state.start?date(state.start):'Beginning'} – ${state.end?date(state.end):'Now'}`,'dates');
 if(state.library!=='all')add(state.library==='shared'?'Shared library':'Personal library','library');
 if(state.duration!=='any')add(state.duration==='short'?'Videos under 30s':'Videos 30s or longer','duration');
 if(state.noAlbum)add('Not in an album','noAlbum');
 if(state.noScreenshots)add('No screenshots','noScreenshots');
 if(state.sort.startsWith('duration'))add('Videos · length order','lengthSort');
 $('#active-filters').innerHTML=chips.join('')||'<span class="all-items-note">No filters. Room for everything.</span>';
 $('#reset').hidden=!chips.length;
 $('#library').value=state.library;$('#duration').value=state.duration;$('#no-album').checked=state.noAlbum;$('#no-screenshots').checked=state.noScreenshots;
 $$('[data-sort]').forEach(b=>b.classList.toggle('selected',b.dataset.sort===state.sort));
}
function render(){
 const focus=document.activeElement;
 let selector=focus?.id?'#'+focus.id:focus?.dataset.type?'[data-type="'+focus.dataset.type+'"]':focus?.hasAttribute('data-favorite')?'[data-favorite]':null;
 renderSurface();renderResults();
 if(selector&&focus&&!focus.isConnected)$('#concept-surface').querySelector(selector)?.focus({preventScroll:true});
}
function chooseYear(y){state.start=y==='all'?'':`${y}-01-01`;state.end=y==='all'?'':`${y}-12-31`;render();}
function reset(){state={...defaults(),album:state.album,sort:state.sort.startsWith('duration')?'captured-desc':state.sort};render();}
function chooseType(t){state.type=t;if(state.sort.startsWith('duration')&&t!=='video')state.sort='captured-desc';if(state.duration!=='any'&&t!=='video')state.duration='any';render();}
function showViewer(id){const a=assets.find(x=>x.id===id);$('#viewer-image').src=a.type==='screenshot'?'assets/screenshot.svg':a.image;$('#viewer-image').alt=a.title;$('#viewer-details').innerHTML=`<h3>${escape(a.title)}</h3><p>${names[a.type]}${a.favorite?' · ♥ Favorite':''}${a.duration?' · '+duration(a.duration):''} · ${a.id}</p><dl><dt>Captured</dt><dd>${date(a.captured)}</dd><dt>Added to iCloud</dt><dd>${date(a.added)}</dd><dt>Album</dt><dd>${a.album||'Not in an album'}</dd><dt>Library</dt><dd>${a.library}</dd></dl><p>Fictional metadata · stock imagery${a.type==='video'?' · still preview, no video playback':''}</p>`;$('#viewer').showModal();}
$('.concepts').addEventListener('click',e=>{const b=e.target.closest('[data-concept]');if(!b)return;concept=b.dataset.concept;$$('[data-concept]').forEach(x=>x.setAttribute('aria-pressed',x===b));$('#concept-kicker').textContent={lens:'FOLLOW YOUR EYE',time:'FIND A SLICE OF LIFE',recipe:'SAY IT WITH A FEW CHOICES'}[concept];render();});
$('#concept-surface').addEventListener('click',e=>{const type=e.target.closest('[data-type]'),fav=e.target.closest('[data-favorite]'),year=e.target.closest('[data-year]'),month=e.target.closest('[data-month]');if(type)chooseType(type.dataset.type);if(fav){state.favorite=!state.favorite;render();}if(year)chooseYear(year.dataset.year);if(month){state.start=monthDate(+month.dataset.month);state.end=monthDate(+month.dataset.month,true);render();}});
$('#concept-surface').addEventListener('change',e=>{const t=e.target;
 if(['lens-year','recipe-year'].includes(t.id))chooseYear(t.value);
 else if(t.id==='recipe-type')chooseType(t.value);
 else if(t.id==='recipe-album'){state.album=t.value;render();}
 else if(t.id==='range-start'||t.id==='range-end'){let start=+$('#range-start').value,end=+$('#range-end').value;if(start>end){if(t.id==='range-start')end=start;else start=end;}state.start=monthDate(start);state.end=monthDate(end,true);render();}
 else if(t.id==='date-start'||t.id==='date-end'){state.start=$('#date-start').value;state.end=$('#date-end').value;if(state.start&&state.end&&state.start>state.end){if(t.id==='date-start')state.end=state.start;else state.start=state.end;}render();}
});
$('#concept-surface').addEventListener('input',e=>{if(!e.target.id.startsWith('range-'))return;let start=+$('#range-start').value,end=+$('#range-end').value;if(start>end){if(e.target.id==='range-start'){$('#range-end').value=start;end=start;}else{$('#range-start').value=end;start=end;}}state.start=monthDate(start);state.end=monthDate(end,true);$$('.bar').forEach((b,i)=>b.classList.toggle('in-range',i>=start&&i<=end));$('#date-start').value=state.start;$('#date-end').value=state.end;renderResults();});
$('#concept-surface').addEventListener('submit',e=>{if(e.target.id!=='query-form')return;e.preventDefault();try{const parsed=parseQuery($('#query').value);state=parsed;render();}catch(error){$('#query-error').textContent=error.message;$('#query-error').hidden=false;$('#query').setAttribute('aria-invalid','true');}});
$('.sidebar').addEventListener('click',e=>{const a=e.target.closest('[data-album]');if(a){state.album=a.dataset.album;render();}});
$('#side-favorites').onclick=()=>{state.favorite=!state.favorite;render();};$('#side-recent').onclick=()=>{state.sort='added-desc';render();};
$('#sort-toggle').onclick=()=>{let open=$('#sort-menu').hidden;$('#sort-menu').hidden=!open;$('#sort-toggle').setAttribute('aria-expanded',open);};
$('#sort-menu').onclick=e=>{const b=e.target.closest('[data-sort]');if(!b)return;state.sort=b.dataset.sort;if(state.sort.startsWith('duration'))state.type='video';$('#sort-menu').hidden=true;$('#sort-toggle').setAttribute('aria-expanded',false);render();};
$('#refine-toggle').onclick=()=>{let open=$('#refinements').hidden;$('#refinements').hidden=!open;$('#refine-toggle').setAttribute('aria-expanded',open);};
$('#refinements').onchange=e=>{let t=e.target;if(t.id==='library')state.library=t.value;if(t.id==='duration'){state.duration=t.value;if(t.value!=='any')state.type='video';}if(t.id==='no-album')state.noAlbum=t.checked;if(t.id==='no-screenshots')state.noScreenshots=t.checked;render();};
$('#active-filters').onclick=e=>{const b=e.target.closest('[data-clear]');if(!b)return;let key=b.dataset.clear;if(key==='dates'){state.start='';state.end='';}else if(key==='lengthSort'){state.sort='captured-desc';}else{state[key]=defaults()[key];if(key==='type'){if(state.sort.startsWith('duration'))state.sort='captured-desc';state.duration='any';}}render();};
$('#reset').onclick=reset;$('#empty-reset').onclick=reset;
$('.trybar').onclick=e=>{const b=e.target.closest('[data-task]');if(!b)return;state=defaults();if(b.dataset.task==='videos'){state.type='video';state.duration='short';}if(b.dataset.task==='added')state.sort='added-desc';if(b.dataset.task==='favorites'){state.favorite=true;state.start='2025-06-01';state.end='2025-08-31';}if(b.dataset.task==='empty'){state.type='video';state.favorite=true;state.library='shared';state.start='2025-01-01';state.end='2025-01-31';}render();$('.playground').scrollIntoView({behavior:matchMedia('(prefers-reduced-motion: reduce)').matches?'instant':'smooth',block:'start'});};
$('#grid').onclick=e=>{const b=e.target.closest('[data-id]');if(b)showViewer(b.dataset.id);};$('#close-viewer').onclick=()=>$('#viewer').close();$('#viewer').onclick=e=>{if(e.target===$('#viewer')&&(e.offsetX<0||e.offsetX>e.target.clientWidth||e.offsetY<0||e.offsetY>e.target.clientHeight))$('#viewer').close();};
$('#theme').onclick=()=>{const light=document.body.classList.toggle('light');$('#theme').textContent=light?'☾':'☼';$('#theme').setAttribute('aria-label',light?'Switch to dark theme':'Switch to light theme');};
$('#copy-feedback').onclick=async()=>{let text=`Chitra filter & sort feedback\nPreferred concept: ${$('#favorite-concept').value}\n${$('#feedback-text').value||'I would like to try this direction.'}`;try{await navigator.clipboard.writeText(text);$('#feedback-status').textContent='Copied. Paste your feedback into our conversation.';}catch{$('#feedback-text').value=text;$('#feedback-text').focus();$('#feedback-text').select();$('#feedback-status').textContent='Select and copy the feedback above, then paste it into our conversation.';}};
document.addEventListener('keydown',e=>{if(e.key==='Escape'){$('#sort-menu').hidden=true;$('#sort-toggle').setAttribute('aria-expanded',false);}if(e.key==='/'&&!['INPUT','TEXTAREA','SELECT'].includes(document.activeElement.tagName)&&!$('#viewer').open){e.preventDefault();concept='recipe';$$('[data-concept]').forEach(b=>b.setAttribute('aria-pressed',b.dataset.concept==='recipe'));$('#concept-kicker').textContent='SAY IT WITH A FEW CHOICES';render();$('#query').focus();}});
document.addEventListener('click',e=>{if(!e.target.closest('.sort-wrap')){$('#sort-menu').hidden=true;$('#sort-toggle').setAttribute('aria-expanded',false);}});
render();
