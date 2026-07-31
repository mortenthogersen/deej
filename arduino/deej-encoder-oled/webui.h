#ifndef WEBUI_H
#define WEBUI_H

const char WEBUI_HTML[] PROGMEM = R"=====(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>deej Controller</title>
<style>
*{box-sizing:border-box;margin:0;padding:0}
body{font:14px system-ui,sans-serif;background:#1a1a2e;color:#eee;max-width:520px;margin:0 auto;padding:16px}
h1{font-size:20px;text-align:center;margin-bottom:12px;color:#e94560}
h1 span{font-size:14px;color:#888;display:block;font-weight:400}
#channels{margin-bottom:16px}
.row{display:flex;align-items:center;gap:8px;padding:8px;background:#16213e;border-radius:8px;margin-bottom:6px}
.row:hover{background:#1a2a4e}
.handle{cursor:grab;color:#555;font-size:18px;user-select:none;padding:0 4px;flex-shrink:0}
.idx{color:#666;font-size:11px;min-width:20px;text-align:center;flex-shrink:0}
.name{flex:1;font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.vol{color:#e94560;font-size:13px;min-width:42px;text-align:right;flex-shrink:0}
.icon-sel{background:#0f3460;color:#eee;border:1px solid #333;border-radius:4px;padding:2px 4px;font-size:12px;flex-shrink:0}
.btn{background:#0f3460;color:#eee;border:none;border-radius:4px;padding:4px 8px;cursor:pointer;font-size:12px;flex-shrink:0}
.btn:hover{background:#1a4a8a}
.btn.danger{background:#5a1a2e}
.btn.danger:hover{background:#8a2a4e}
.btn.up,.btn.down{min-width:28px;text-align:center;font-weight:bold}
.add-row{display:flex;gap:8px;margin-top:12px}
.add-row input{flex:1;background:#0f3460;color:#eee;border:1px solid #333;border-radius:4px;padding:8px;font-size:14px}
.add-row select{background:#0f3460;color:#eee;border:1px solid #333;border-radius:4px;padding:8px;font-size:14px}
.add-row .btn{min-width:60px;font-size:14px;padding:8px}
.empty{text-align:center;color:#555;padding:24px}
.stats{text-align:center;color:#555;font-size:11px;margin-top:16px}
.slider{-webkit-appearance:none;appearance:none;width:100%;height:6px;background:#333;border-radius:3px;outline:none;cursor:pointer}
.slider::-webkit-slider-thumb{-webkit-appearance:none;appearance:none;width:18px;height:18px;border-radius:50%;background:#e94560;cursor:pointer}
.slider::-moz-range-thumb{width:18px;height:18px;border-radius:50%;background:#e94560;border:none;cursor:pointer}
.slider-wrap{flex:1;min-width:60px}
</style>
</head>
<body>
<h1>deej Controller<span id="ip"></span><span id="deejstat"></span></h1>
<div id="channels"></div>
<div class="add-row">
<input id="newName" placeholder="Channel name" maxlength="24">
<select id="newIcon"></select>
<button class="btn" onclick="addChannel()">Add</button>
</div>
<div class="add-row" style="margin-bottom:12px">
<label style="flex:1;font-size:13px;color:#888">Screensaver</label>
<select id="saverMode" onchange="setSaver()" style="background:#0f3460;color:#eee;border:1px solid #333;border-radius:4px;padding:4px 8px;font-size:14px">
<option value=0>Eyes</option>
<option value=1>Dim screen</option>
</select>
<button class="btn" onclick="fetch('/api/display/off',{method:'POST'})">Turn Off Display</button>
</div>
<div class="add-row" style="margin-bottom:6px">
<label style="flex:1;font-size:13px;color:#888">WiFi SSID</label>
<input id="wifiSsid" maxlength="32" style="flex:1;background:#0f3460;color:#eee;border:1px solid #333;border-radius:4px;padding:4px 8px;font-size:12px">
</div>
<div class="add-row" style="margin-bottom:6px">
<label style="flex:1;font-size:13px;color:#888">WiFi password</label>
<input id="wifiPass" type="password" maxlength="64" style="flex:1;background:#0f3460;color:#eee;border:1px solid #333;border-radius:4px;padding:4px 8px;font-size:12px">
</div>
<div class="add-row" style="margin-bottom:6px">
<label style="flex:1;font-size:13px;color:#888">deej IP (auto = mDNS)</label>
<input id="deejIp" maxlength="15" placeholder="auto" style="flex:1;background:#0f3460;color:#eee;border:1px solid #333;border-radius:4px;padding:4px 8px;font-size:12px">
</div>
<div class="add-row" style="margin-bottom:12px">
<label style="flex:1;font-size:13px;color:#888">deej port</label>
<input id="deejPort" maxlength="5" value="4729" style="flex:1;background:#0f3460;color:#eee;border:1px solid #333;border-radius:4px;padding:4px 8px;font-size:12px">
<button class="btn" onclick="saveNet()">Save Network</button>
</div>
<div class="stats">Channels saved automatically</div>
<script>
var I={n:["Speaker","Gamepad","Headset","Globe","Music","Mic"]};
var s=document.getElementById('newIcon');
I.n.forEach(function(n,i){s.innerHTML+='<option value='+i+'>'+n+'</option>'});
function L(){fetch('/api/channels').then(function(r){return r.json()}).then(function(d){
var h='';if(!d.length){h='<div class=empty>No channels. Add one below.</div>'}
d.forEach(function(c,i){h+=R(c,i,d.length)});
document.getElementById('channels').innerHTML=h;
document.getElementById('ip').textContent=' | '+d.length+' channels';
})}
function R(c,i,t){return'<div class=row>'+
'<span class=idx>'+(i+1)+'</span>'+
'<select class=icon-sel onchange="setIcon('+i+',this.value)">'+I.n.map(function(n,j){return'<option value='+j+(c.icon==j?' selected':'')+'>'+n+'</option>'}).join('')+'</select>'+
'<span class=name>'+E(c.name)+'</span>'+
'<div class=slider-wrap><input type=range class=slider min=0 max=100 value='+c.volume+' oninput="setVol('+i+',this.value)"></div>'+
'<span class=vol>'+c.volume+'%</span>'+
'<button class="btn up" onclick="moveUp('+i+')" '+(i==0?'disabled':'')+'>&#9650;</button>'+
'<button class="btn down" onclick="moveDown('+i+')" '+(i==t-1?'disabled':'')+'>&#9660;</button>'+
'<button class="btn danger" onclick="del('+i+')">X</button>'+
'</div>'}
function E(s){return s.replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;')}
function addChannel(){var n=document.getElementById('newName').value.trim();if(!n)return;
var ic=document.getElementById('newIcon').value;
fetch('/api/channels',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({name:n,icon:parseInt(ic)})}).then(function(){L();document.getElementById('newName').value=''})}
function del(i){if(!confirm('Delete channel '+i+'?'))return;
fetch('/api/channels?index='+i,{method:'DELETE'}).then(function(){L()})}
function moveUp(i){if(i<1)return;fetch('/api/reorder',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({from:i,to:i-1})}).then(function(){L()})}
function moveDown(i){fetch('/api/reorder',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({from:i,to:i+1})}).then(function(){L()})}
function setIcon(i,v){fetch('/api/channels?index='+i,{method:'PUT',headers:{'Content-Type':'application/json'},body:JSON.stringify({icon:parseInt(v)})}).then(function(){L()})}
function setVol(i,v){fetch('/api/volume',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({index:i,volume:parseInt(v)})})}
function setSaver(){var m=document.getElementById('saverMode').value;fetch('/api/settings',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({saver:parseInt(m)})})}
function saveNet(){var p=parseInt(document.getElementById('deejPort').value)||4729;
fetch('/api/settings',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({wifi_ssid:document.getElementById('wifiSsid').value,wifi_pass:document.getElementById('wifiPass').value,deej_ip:document.getElementById('deejIp').value,deej_port:p})})}
function loadSettings(){fetch('/api/settings').then(function(r){return r.json()}).then(function(d){document.getElementById('saverMode').value=d.saver;
document.getElementById('wifiSsid').value=d.wifi_ssid||'';document.getElementById('wifiPass').value=d.wifi_pass||'';
document.getElementById('deejIp').value=d.deej_ip||'auto';document.getElementById('deejPort').value=d.deej_port||4729})}
function status(){fetch('/api/status').then(function(r){return r.json()}).then(function(d){document.getElementById('deejstat').textContent=' | deej '+(d.deej?'connected':'offline')})}
status();setInterval(status,3000);
function refreshVols(){fetch('/api/channels').then(function(r){return r.json()}).then(function(d){
var rows=document.querySelectorAll('.row');d.forEach(function(c,i){if(rows[i]){
var sl=rows[i].querySelector('.slider');var vl=rows[i].querySelector('.vol');
if(document.activeElement!==sl)sl.value=c.volume;vl.textContent=c.volume+'%'}})})}
L();setInterval(refreshVols,3000);setInterval(L,30000);setTimeout(loadSettings,500);
</script>
</body>
</html>
)=====";

#endif
