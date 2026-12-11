import {assets,defaults,filterAssets} from './model.js';
import {exampleRequests,interpretDemoRequest,inspectDemoCandidates} from './assistant.js';
let state=defaults(),concept='lens',answer=null,draft='',mode='metadata',unavailable=false,selected=new Set(),visualIds=null;
const $=s=>document.querySelector(s), $$=s=>[...document.querySelectorAll(s)];
const names={all:'Everything',photo:'Photos',video:'Videos',live:'Live Photos',screenshot:'Screenshots'};
const sorts={'captured-desc':'Captured · newest','captured-asc':'Captured · oldest','added-desc':'Added · newest','added-asc':'Added · oldest','duration-desc':'Videos · longest','duration-asc':'Videos · shortest'};
const escape=s=>String(s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
const date=s=>new Date(s+'T12:00:00Z').toLocaleDateString('en-US',{month:'short',day:'numeric',year:'numeric',timeZone:'UTC'});
const duration=n=>`${Math.floor(n/60)}:${String(n%60).padStart(2,'0')}`;
function pill(label,attr,active){return `<button class="pill" ${attr} aria-pressed="${active}">${label}</button>`;}
function renderSurface(){
 if(concept==='lens'){
 const images={all:'coast',photo:'mountain',video:'sea',live:'flowers',screenshot:'screenshot'};
 $('#concept-surface').innerHTML=`<div class="lens-dock">${Object.keys(names).map(t=>`<button class="lens" data-type="${t}" aria-pressed="${state.type===t}" style="--cover:url('assets/${images[t]}.${t==='screenshot'?'svg':'jpg'}')"><span><strong>${names[t]}</strong><small>${filterAssets(assets,{...state,type:t,sort:state.sort.startsWith('duration')?'captured-desc':state.sort}).length} items</small></span></button>`).join('')}</div><div class="layer-row">${pill('♡ Favorites','data-favorite',state.favorite)}<span class="hint">Choose a lens. Add detail with Refine.</span></div>`;
 return;
 }
 let response='';
 if(answer){
  response=`<div class="agent-answer" role="status"><span class="agent-spark">✳</span><div><p>${escape(answer.message)}</p>`;
  if(answer.kind==='clarify')response+=`<div class="response-actions">${answer.choices.map(c=>`<button data-request="${c}">${c}</button>`).join('')}</div>`;
  if(answer.kind==='plan')response+=`<div class="response-actions"><button data-request="Only favorites">Only favorites</button><button id="edit-filters">Adjust filters</button></div><small>Scripted plan · local filtering · no photo pixels sent</small>`;
  if(answer.kind==='capability')response+=`<div class="response-actions"><button id="try-thumbnails">Explore selected thumbnails</button></div><small>On-device visual indexing is a future design, not connected here.</small>`;
  if(answer.kind==='consent')response+=`<div class="consent-note"><strong>Selected-thumbnail approach</strong><span>In a real integration, the thumbnails you choose would leave this device and reach your configured provider. Only selected candidates can be judged.</span></div><div class="response-actions"><button id="inspect-selected" ${selected.size<1?'disabled':''}>Preview ${selected.size} selected thumbnail${selected.size===1?'':'s'}</button><button id="cancel-review">Cancel review</button><small>Choose 1–4 photos below. This demo uploads nothing.</small></div>`;
  if(answer.kind==='visual')response+=`<small>Showing curated fixture matches from ${answer.inspected} selected candidates only. Not an exhaustive library search. No model was called.</small><div class="response-actions"><button id="clear-visual">Back to all candidates</button><button data-request="Only favorites">Only favorites</button></div>`;
  if(answer.kind==='unavailable')response+=`<div class="response-actions"><button id="use-filters">Use manual lenses</button><button id="retry-agent">Simulate reconnect</button></div>`;
  response+='</div></div>';
 }
 $('#concept-surface').innerHTML=`<div class="ask-panel"><div class="ask-title"><span class="agent-spark">✳</span><div><strong>What are you looking for?</strong><small>Your Omarchy agent helps shape the search.</small></div><span class="demo-badge">SCRIPTED DEMO</span></div><form id="ask-form"><input id="ask-query" type="text" autocomplete="off" aria-label="Describe photos to find" placeholder="Find my favorite short videos…" value="${escape(draft)}"><button type="submit">Find photos</button></form><div class="example-requests">${exampleRequests.map(q=>`<button data-request="${q}">${q}</button>`).join('')}</div><div class="agent-options"><label><input type="radio" name="privacy" value="metadata" ${mode==='metadata'?'checked':''}> Keep pixels local</label><label><input type="radio" name="privacy" value="thumbnails" ${mode==='thumbnails'?'checked':''}> Selected thumbnails</label><label class="failure-toggle"><input type="checkbox" id="agent-offline" ${unavailable?'checked':''}> Simulate unavailable</label></div><p class="agent-disclosure">No AI connected. Five scripted examples explore the interaction. ${mode==='metadata'?'A real cloud agent would receive your request, including private details you type; photo pixels stay here.':'A real integration would ask before sharing chosen thumbnails with your configured provider. This page sends nothing.'}</p></div>${response}`;
}
function renderResults(){
 const candidates=filterAssets(assets,state);
 const result=visualIds?candidates.filter(a=>visualIds.includes(a.id)):candidates;
 $('#result-count').textContent=`${result.length} ${result.length===1?'item':'items'}`;
 $('#result-description').textContent=state.start||state.end?'in your capture-date window':'a little closer to what you had in mind';
 $('#scope-title').textContent=state.album==='all'?'All photos':state.album;
 $('#sort-label').textContent=sorts[state.sort];
 $('#order-note').textContent=(state.sort.startsWith('added')?'DATE ADDED':state.sort.startsWith('duration')?'VIDEO LENGTH':'CAPTURE DATE')+(state.sort.endsWith('asc')?' ↑':' ↓');
 $('#grid').innerHTML=result.map(a=>`<button class="photo" data-id="${a.id}" aria-pressed="${selected.has(a.id)}" aria-label="${escape(`${a.title}, ${names[a.type]}, captured ${date(a.captured)}${a.favorite?', favorite':''}`)}"><img src="${a.type==='screenshot'?'assets/screenshot.svg':a.image}" alt="${escape(a.title)}" loading="lazy" width="360" height="320">${a.favorite?'<span class="heart" aria-hidden="true">♥</span>':''}<span class="photo-date">${date(state.sort.startsWith('added')?a.added:a.captured)}</span><span class="media-badge">${a.type==='video'?'▶ '+duration(a.duration):a.type==='live'?'◉ LIVE':a.type==='screenshot'?'▣ SCREEN':''}</span></button>`).join('');
 $('#grid').classList.toggle('choosing',answer?.kind==='consent');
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
 if(visualIds)add('Selected-thumbnail matches','visual');
 $('#active-filters').innerHTML=chips.join('')||'<span class="all-items-note">No filters. Room for everything.</span>';
 $('#reset').hidden=!chips.length;
 $('#capture-from').value=state.start;$('#capture-to').value=state.end;
 $('#library').value=state.library;$('#duration').value=state.duration;$('#no-album').checked=state.noAlbum;$('#no-screenshots').checked=state.noScreenshots;
 $$('[data-sort]').forEach(b=>b.classList.toggle('selected',b.dataset.sort===state.sort));
}
function render(){
 const focus=document.activeElement;
 let selector=focus?.id?'#'+focus.id:focus?.dataset.id?'[data-id="'+focus.dataset.id+'"]':focus?.dataset.type?'[data-type="'+focus.dataset.type+'"]':focus?.hasAttribute('data-favorite')?'[data-favorite]':null;
 const cursor=focus?.selectionStart;
 renderSurface();renderResults();
 if(selector&&focus&&!focus.isConnected){const replacement=$(selector);replacement?.focus({preventScroll:true});if(replacement?.type==='text'&&cursor!=null)replacement.setSelectionRange(cursor,cursor);}
}
function switchConcept(next){concept=next;$$('[data-concept]').forEach(x=>x.setAttribute('aria-pressed',x.dataset.concept===next));$('#concept-kicker').textContent=next==='lens'?'FOLLOW YOUR EYE':'YOUR WORDS. YOUR AGENT.';render();}
function reset(){state={...defaults(),album:state.album,sort:state.sort.startsWith('duration')?'captured-desc':state.sort};visualIds=null;selected.clear();answer=null;render();}
function chooseType(t){state.type=t;if(state.sort.startsWith('duration')&&t!=='video')state.sort='captured-desc';if(state.duration!=='any'&&t!=='video')state.duration='any';visualIds=null;selected.clear();answer=null;render();}
function runRequest(request){
 draft=request;selected.clear();const refine=request.toLowerCase()==='only favorites';
 const next=interpretDemoRequest(request,state,{mode,unavailable,refine});
 if(!refine&&['plan','consent'].includes(next.kind))visualIds=null;
 if(next.state&&(next.kind==='plan'||next.kind==='consent'))state=next.state;
 answer=next;render();
}
function showViewer(id){const a=assets.find(x=>x.id===id);$('#viewer-image').src=a.type==='screenshot'?'assets/screenshot.svg':a.image;$('#viewer-image').alt=a.title;$('#viewer-details').innerHTML=`<h3>${escape(a.title)}</h3><p>${names[a.type]}${a.favorite?' · ♥ Favorite':''}${a.duration?' · '+duration(a.duration):''} · ${a.id}</p><dl><dt>Captured</dt><dd>${date(a.captured)}</dd><dt>Added to iCloud</dt><dd>${date(a.added)}</dd><dt>Album</dt><dd>${a.album||'Not in an album'}</dd><dt>Library</dt><dd>${a.library}</dd></dl><p>Fictional metadata · stock imagery${a.type==='video'?' · still preview, no video playback':''}</p>`;$('#viewer').showModal();}
$('.concepts').onclick=e=>{const b=e.target.closest('[data-concept]');if(b)switchConcept(b.dataset.concept);};
$('#concept-surface').addEventListener('input',e=>{if(e.target.id==='ask-query')draft=e.target.value;});
$('#concept-surface').addEventListener('submit',e=>{if(e.target.id!=='ask-form')return;e.preventDefault();runRequest($('#ask-query').value);});
$('#concept-surface').addEventListener('change',e=>{if(e.target.name==='privacy'){mode=e.target.value;selected.clear();visualIds=null;answer=null;render();}if(e.target.id==='agent-offline'){unavailable=e.target.checked;render();}});
$('#concept-surface').addEventListener('click',e=>{
 const type=e.target.closest('[data-type]'),fav=e.target.closest('[data-favorite]'),request=e.target.closest('[data-request]');
 if(type)chooseType(type.dataset.type);
 if(fav){state.favorite=!state.favorite;render();}
 if(request)runRequest(request.dataset.request);
 if(e.target.id==='edit-filters'){$('#refinements').hidden=false;$('#refine-toggle').setAttribute('aria-expanded','true');$('#capture-from').focus();}
 if(e.target.id==='try-thumbnails'){mode='thumbnails';runRequest('Find photos with water');}
 if(e.target.id==='cancel-review'){answer=null;selected.clear();render();}
 if(e.target.id==='inspect-selected'){
  try{visualIds=inspectDemoCandidates(assets,state,[...selected]);answer={kind:'visual',message:`${visualIds.length} fixture match${visualIds.length===1?'':'es'} in your selected photos.`,inspected:selected.size};selected.clear();render();}catch(error){answer={kind:'unsupported',message:error.message};render();}
 }
 if(e.target.id==='clear-visual'){visualIds=null;answer=null;render();}
 if(e.target.id==='use-filters')switchConcept('lens');
 if(e.target.id==='retry-agent'){unavailable=false;runRequest(draft);}
});
$('.sidebar').onclick=e=>{const a=e.target.closest('[data-album]');if(a){state.album=a.dataset.album;answer=null;selected.clear();visualIds=null;render();}};
$('#side-favorites').onclick=()=>{state.favorite=!state.favorite;render();};$('#side-recent').onclick=()=>{state.sort='added-desc';render();};
$('#sort-toggle').onclick=()=>{const open=$('#sort-menu').hidden;$('#sort-menu').hidden=!open;$('#sort-toggle').setAttribute('aria-expanded',open);};
$('#sort-menu').onclick=e=>{const b=e.target.closest('[data-sort]');if(!b)return;state.sort=b.dataset.sort;if(state.sort.startsWith('duration'))state.type='video';$('#sort-menu').hidden=true;$('#sort-toggle').setAttribute('aria-expanded',false);render();};
$('#refine-toggle').onclick=()=>{const open=$('#refinements').hidden;$('#refinements').hidden=!open;$('#refine-toggle').setAttribute('aria-expanded',open);};
$('#refinements').onchange=e=>{const t=e.target;if(t.id==='library')state.library=t.value;if(t.id==='duration'){state.duration=t.value;if(t.value!=='any')state.type='video';}if(t.id==='no-album')state.noAlbum=t.checked;if(t.id==='no-screenshots')state.noScreenshots=t.checked;if(t.id==='capture-from'){state.start=t.value;if(state.end&&state.start>state.end)state.end=state.start;}if(t.id==='capture-to'){state.end=t.value;if(state.start&&state.end&&state.start>state.end)state.start=state.end;}selected.clear();if(answer?.kind==='consent')answer=null;render();};
$('#active-filters').onclick=e=>{const b=e.target.closest('[data-clear]');if(!b)return;const key=b.dataset.clear;if(key==='dates'){state.start='';state.end='';}else if(key==='lengthSort')state.sort='captured-desc';else if(key==='visual'){visualIds=null;answer=null;}else{state[key]=defaults()[key];if(key==='type'){if(state.sort.startsWith('duration'))state.sort='captured-desc';state.duration='any';}}selected.clear();if(answer?.kind==='consent')answer=null;render();};
$('#reset').onclick=reset;$('#empty-reset').onclick=reset;
$('.trybar').onclick=e=>{const b=e.target.closest('[data-task]');if(!b)return;state=defaults();switchConcept('ask');runRequest({videos:'Favorite videos under 30 seconds',added:'Old photos added recently',visual:'Find photos with water',clarify:'Photos from summer'}[b.dataset.task]);$('.playground').scrollIntoView({behavior:matchMedia('(prefers-reduced-motion: reduce)').matches?'instant':'smooth',block:'start'});};
$('#grid').onclick=e=>{const b=e.target.closest('[data-id]');if(!b)return;if(answer?.kind==='consent'){const id=b.dataset.id;if(selected.has(id))selected.delete(id);else if(selected.size<4)selected.add(id);render();}else showViewer(b.dataset.id);};
$('#close-viewer').onclick=()=>$('#viewer').close();
$('#theme').onclick=()=>{const light=document.body.classList.toggle('light');$('#theme').textContent=light?'☾':'☼';$('#theme').setAttribute('aria-label',light?'Switch to dark theme':'Switch to light theme');};
$('#copy-feedback').onclick=async()=>{const text=`Chitra filter & agent search feedback\nPreferred direction: ${$('#favorite-concept').value}\n${$('#feedback-text').value||'I would like to try this direction.'}`;try{await navigator.clipboard.writeText(text);$('#feedback-status').textContent='Copied. Paste your feedback into our conversation.';}catch{$('#feedback-text').value=text;$('#feedback-text').focus();$('#feedback-text').select();$('#feedback-status').textContent='Select and copy the feedback above, then paste it into our conversation.';}};
document.addEventListener('keydown',e=>{if(e.key==='Escape'){$('#sort-menu').hidden=true;$('#sort-toggle').setAttribute('aria-expanded',false);}if(e.key==='/'&&!['INPUT','TEXTAREA','SELECT'].includes(document.activeElement.tagName)&&!$('#viewer').open){e.preventDefault();switchConcept('ask');$('#ask-query').focus();}});
document.addEventListener('click',e=>{if(!e.target.closest('.sort-wrap')){$('#sort-menu').hidden=true;$('#sort-toggle').setAttribute('aria-expanded',false);}});
render();
