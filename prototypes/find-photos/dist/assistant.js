// Scripted interaction fixture only. This module never calls an AI service.
import {defaults,filterAssets} from './model.js';
export const exampleRequests=['Favorite videos under 30 seconds','Photos from Coast days','Old photos added recently','Find photos with water','Photos from summer'];
export function interpretDemoRequest(request,current=defaults(),options={}){
 const q=request.trim().toLowerCase().replace(/[?.!]+$/,'');
 if(options.unavailable)return {kind:'unavailable',message:'Your agent is unavailable. Keep browsing with filters, or try the agent again later.'};
 if(!q)return {kind:'unsupported',message:'Tell me what you want to find, or try an example below.'};
 const s=options.refine?{...current}:defaults();
 if(q==='only favorites'){s.favorite=true;return {kind:'plan',state:s,message:'Kept your other filters and narrowed to favorites.'};}
 if(q==='show all videos'){s.type='video';return {kind:'plan',state:s,message:'Videos from the current scope.'};}
 if(q==='favorite videos under 30 seconds'){s.type='video';s.favorite=true;s.duration='short';return {kind:'plan',state:s,message:'Favorite videos shorter than 30 seconds. Dates and albums are unrestricted.'};}
 if(q==='photos from coast days'){s.type='photo';s.album='Coast days';return {kind:'plan',state:s,message:'Photos in your Coast days album. This matches album membership, not what is in the picture.'};}
 if(q==='old photos added recently'){s.type='photo';s.sort='added-desc';s.end='2024-12-31';return {kind:'plan',state:s,message:'For this demo, “old” means captured before 2025. Ordered by date added to iCloud, newest first.'};}
 if(q==='photos from summer')return {kind:'clarify',message:'Which summer did you mean?',choices:['Summer 2024','Summer 2025']};
 if(q==='summer 2024'||q==='summer 2025'){const year=q.slice(-4);s.type='photo';s.start=year+'-06-01';s.end=year+'-08-31';return {kind:'plan',state:s,message:`June through August ${year}. Dates use the Northern Hemisphere summer for this demo.`};}
 if(q==='find photos with water'){
  s.type='photo';
  if(options.mode!=='thumbnails')return {kind:'capability',message:'The catalog can filter dates and albums, but cannot tell what a photo depicts. Keep pixels local with a future visual index, or preview the selected-thumbnail approach.',state:s};
  return {kind:'consent',state:s,message:'First narrow to photos. Choose up to 4 candidates to share with your configured AI provider for this request. This prototype sends nothing.'};
 }
 return {kind:'unsupported',message:'This is a scripted interaction study, not a connected AI. Try one of the five example requests; arbitrary natural-language interpretation is not implemented.'};
}
export const waterFixtureIds=new Set(['demo-01','demo-05','demo-17','demo-21','demo-33','demo-37']);
export function inspectDemoCandidates(items,state,selected){
 const allowed=new Set(filterAssets(items,state).map(a=>a.id));
 if(!Array.isArray(selected)||selected.length<1||selected.length>4||new Set(selected).size!==selected.length||selected.some(id=>!allowed.has(id)))throw Error('Choose 1–4 distinct photos from the current candidates.');
 return selected.filter(id=>waterFixtureIds.has(id));
}
