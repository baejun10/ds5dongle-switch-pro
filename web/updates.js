import {featurePayload} from './config.js';

export function compareVersions(a,b){
  const parse=value=>{const m=/^v?(\d+)\.(\d+)\.(\d+)(?:-alpha\.(\d+))?$/.exec(value);if(!m)throw Error('不支持的版本号');return [+m[1],+m[2],+m[3],m[4]===undefined?1e9:+m[4]];};
  const x=parse(a),y=parse(b);for(let i=0;i<x.length;i++)if(x[i]!==y[i])return Math.sign(x[i]-y[i]);return 0;
}
export const firmwareRevision=value=>Number(/\br(\d+)\b/.exec(value)?.[1]||0);
export const firmwareSupportsUpdate=value=>/^LCT616-DS5 \d+\.\d+ Pro-dev1 r\d+(?: u1-a\d+)?$/.test(value);
export function firmwareDowngrade(target,current){
  const wanted=firmwareRevision(target.revision||''),running=firmwareRevision(current||'');
  if(wanted!==running)return wanted<running;
  const installed=Number(/\bu1-a(\d+)\b/.exec(current||'')?.[1]||0);
  const selected=Number(/-alpha\.(\d+)$/.exec(target.tag||'')?.[1]||0);
  return !!installed&&!!selected&&selected<installed;
}
export function updateStatus(bytes){
  if(bytes.length<11)throw Error('升级状态报告不完整');
  const view=new DataView(bytes.buffer,bytes.byteOffset,bytes.byteLength);
  return {state:bytes[2],received:view.getUint32(3,true),total:view.getUint32(7,true)};
}
export function crc32(bytes){
  let crc=0xffffffff;for(const byte of bytes){crc^=byte;for(let i=0;i<8;i++)crc=(crc>>>1)^(0xedb88320&-(crc&1));}return (crc^0xffffffff)>>>0;
}
const delay=ms=>new Promise(resolve=>setTimeout(resolve,ms));
const errors={1:'升级请求格式不匹配',2:'接收器分区或板型不支持升级',3:'接收器 Flash 操作失败',4:'升级数据顺序异常',5:'接收器回读校验失败',6:'固件镜像格式无效',7:'升级会话超时'};

export async function uploadFirmware(device,image,meta,{progress=()=>{},signal,sleep=delay,pollMs=10}={}){
  if(image.length!==meta.size||image.length<4096||image.length>0x168000||crc32(image)!==meta.crc32)throw Error('固件下载大小或校验不匹配');
  const digest=await crypto.subtle.digest('SHA-256',image);
  if([...new Uint8Array(digest)].map(x=>x.toString(16).padStart(2,'0')).join('')!==meta.sha256)throw Error('固件 SHA256 校验失败');
  if((meta.transfer_protocol??meta.update_protocol)!==1)throw Error('此发布版本不支持 USB 自动升级');
  let activating=false;
  const canceled=()=>{if(signal?.aborted&&!activating)throw Error('升级已取消，未切换启动固件');};
  const send=async bytes=>{const packet=new Uint8Array(63);packet.set(bytes);await device.sendFeatureReport(0xf6,packet);};
  const wait=async(predicate,timeout)=>{
    const until=Date.now()+timeout;
    while(Date.now()<until){
      canceled();const status=updateStatus(featurePayload(await device.receiveFeatureReport(0xf9),0xf9));
      if(status.state&128){const error=Error(errors[status.state&127]||'接收器升级失败');error.receiverError=true;throw error;}
      if(predicate(status))return status;
      await sleep(pollMs);
    }
    throw Error('等待接收器升级响应超时');
  };
  try{
    canceled();await send([0x23]);await wait(s=>s.state===0,5000);
    const start=new Uint8Array(16);start.set([0x20,68,83,53,85,1,1,1]);
    const header=new DataView(start.buffer);header.setUint32(8,image.length,true);header.setUint32(12,meta.crc32,true);
    await send(start);progress('erase',0);await wait(s=>s.state===2&&s.total===image.length&&s.received===0,180000);
    for(let offset=0;offset<image.length;){
      canceled();const count=Math.min(57,image.length-offset),packet=new Uint8Array(6+count);
      packet[0]=0x21;new DataView(packet.buffer).setUint32(1,offset,true);packet[5]=count;packet.set(image.subarray(offset,offset+count),6);
      // Explicit byte offsets make retransmission safe after a lost ACK.
      for(let attempt=0;;attempt++){
        try{await send(packet);await wait(s=>s.state===2&&s.received===offset+count,10000);break;}
        catch(error){if(attempt>=2||signal?.aborted||error.receiverError)throw error;await sleep(50);}
      }
      offset+=count;if(offset%8192<57||offset===image.length)progress('write',offset/image.length);
    }
    progress('verify',1);await send([0x22]);await wait(s=>s.state===4&&s.received===image.length,180000);
    canceled();activating=true;progress('activate',1);await send([0x24]);
    try{await wait(s=>s.state===5,5000);}catch(error){
      // A reboot can remove the HID interface before the final ACK. The
      // caller must verify the new running revision after reconnection.
      if(error.receiverError)throw error;
    }
  }catch(error){
    if(!activating){try{await send([0x23]);}catch{/* Disconnect leaves the active slot intact. */}}
    else if(!error.receiverError)throw Error('已发出固件切换请求，请重新连接并核对版本。'+error.message);
    throw error;
  }
}

export function mountUpdates({getReceiver,run,afterFirmware}){
  const $=id=>document.getElementById(id);
  let token='',release=null,latest=null,prepared=null,checking=false,installing=false,controller=null,selectionGeneration=0;
  const message=text=>{$('update-message').textContent=text;};
  const request=async(path,{method='GET',body,binary=false}={})=>{
    const response=await fetch('/api/updates/'+path,{method,cache:'no-store',headers:{'X-DS5-Update-Token':token,...(body?{'Content-Type':'application/json'}:{})},...(body?{body:JSON.stringify(body)}:{})});
    if(!response.ok){let detail;try{detail=(await response.json()).error;}catch{}const error=Error(detail||'更新服务不可用，请重新启动本地配置工具');error.httpStatus=response.status;throw error;}
    return binary?new Uint8Array(await response.arrayBuffer()):response.json();
  };
  function render(){
    const receiver=getReceiver(),selectedPrepared=!!prepared&&!!release&&prepared.tag===release.tag;
    const target=selectedPrepared?prepared.revision:release?.revision||'';
    const appUpdate=selectedPrepared?prepared.app_update??release.app_update:release?.app_update;
    $('update-current').textContent=receiver.firmware||'连接接收器后读取';
    $('update-target').textContent=latest?`${latest.tag}${latest.revision?' / '+latest.revision:''}`:'尚未检查';
    const available=!!latest&&(latest.app_update||!!receiver.device&&firmwareRevision(latest.revision)>firmwareRevision(receiver.firmware||''));
    $('update-banner').hidden=!available;
    $('update-banner-text').textContent=available?`发现 ${latest.tag}${latest.revision?' / '+latest.revision:''}，可查看更新内容并确认安装。`:'';
    $('update-review').disabled=checking||installing||!release||!(release.app_update||receiver.device);
    $('update-check').disabled=checking||installing;
    $('update-version').disabled=checking||installing||!$('update-version').options.length;
    $('update-support').textContent=!receiver.device?'连接接收器后可核对固件升级能力。':receiver.ota&&firmwareSupportsUpdate(receiver.firmware)?'此接收器支持 USB 升级，设置与配对数据保留。':'此固件不支持 USB 升级。请先手动刷入 r16 或更新固件，或带 u1 回补标识的旧版固件一次；配置工具可单独自动更新。';
    $('update-app-choice').disabled=!appUpdate;
    $('update-fw-choice').disabled=!receiver.device||!receiver.ota||!/^r\d+$/.test(target)||!prepared||
      (prepared.transfer_protocol??prepared.update_protocol)!==1||!firmwareSupportsUpdate(receiver.firmware);
    updateConfirmation();
  }
  function showRelease(){
    $('update-notes').textContent=release?.notes||'此版本未提供更新说明。';
    $('update-release-link').href=release?.url||'https://github.com/infinitytom/ds5dongle-switch-pro/releases';
    $('update-release-link').hidden=!release;
  }
  function updateConfirmation(){
    const fw=$('update-fw-choice').checked&&!$('update-fw-choice').disabled;
    const app=$('update-app-choice').checked&&!$('update-app-choice').disabled;
    const losesUpdater=prepared&&prepared.update_protocol!==1;
    const needsAck=fw&&(firmwareDowngrade(prepared||{},getReceiver().firmware)||losesUpdater);
    $('update-downgrade-row').hidden=!needsAck;
    $('update-downgrade-text').textContent=losesUpdater?'我确认刷入旧固件，刷入后将失去 USB 升级能力；恢复升级需先手动刷入 r16 或更新固件。':'我确认回退到较旧固件，接受该版本的功能与行为变化。';
    $('update-confirm').disabled=installing||(!fw&&!app)||(needsAck&&!$('update-downgrade-ack').checked);
  }
  async function selectVersion(tag){
    if(checking||installing)return;
    const generation=++selectionGeneration;checking=true;prepared=null;release=null;render();
    message('正在读取所选版本…');
    try{
      const result=await request('release?tag='+encodeURIComponent(tag));
      if(generation!==selectionGeneration)return;
      release=result;showRelease();message(`已选择 ${release.tag}，可查看详情并确认刷入。`);
    }catch(error){if(generation===selectionGeneration)message(error.message);}
    finally{if(generation===selectionGeneration){checking=false;render();}}
  }
  async function check(refresh){
    if(checking||installing)return;checking=true;render();message('正在检查 GitHub Release…');
    try{
      const state=await request('state');token=state.token;$('update-app-current').textContent=state.version;
      const selected=$('update-version').value;
      latest=await request('check'+(refresh?'?refresh=1':''));
      let versions,listFailed=false;
      try{versions=(await request('versions'+(refresh?'?refresh=1':''))).versions;}catch{versions=[{tag:latest.tag,title:latest.tag,available:true}];listFailed=true;}
      if(!versions.some(item=>item.tag===latest.tag))versions.unshift({tag:latest.tag,title:latest.tag,available:true});
      $('update-version').replaceChildren();
      for(const item of versions){const option=document.createElement('option');option.value=item.tag;option.textContent=`${item.tag}${item.prerelease?'（预发布）':''}${item.available===false?'（附件不完整）':''}`;option.disabled=item.available===false;$('update-version').append(option);}
      $('update-version').value=versions.some(item=>item.tag===selected&&item.available!==false)?selected:latest.tag;
      release=$('update-version').value===latest.tag?latest:await request('release?tag='+encodeURIComponent($('update-version').value));
      prepared=null;showRelease();
      const newer=latest.app_update||firmwareRevision(latest.revision)>firmwareRevision(getReceiver().firmware||'');
      message(newer?'发现可用更新。查看详情后可确认安装。':'已是当前可用版本。');
      if(listFailed)message('最新版本检查成功，历史版本暂时无法获取，可稍后重新检查。');
    }catch(error){message('暂时无法检查更新，离线配置仍可使用。'+error.message);}
    finally{checking=false;render();}
  }
  $('update-check').onclick=()=>check(true);
  $('update-version').onchange=()=>selectVersion($('update-version').value);
  $('update-open').onclick=()=>document.querySelector('.nav-item[data-view="updates"]').click();
  $('update-review').onclick=()=>run(async()=>{
    checking=true;render();message('正在下载并校验更新包…');
    try{
      prepared=await request('prepare',{method:'POST',body:{tag:release.tag}});
      if(firmwareRevision(prepared.revision)!==firmwareRevision(release.revision)&&release.revision)throw Error('发布说明与附件版本不一致');
      render();$('update-app-choice').checked=!$('update-app-choice').disabled;
      $('update-fw-choice').checked=!$('update-fw-choice').disabled;
      $('update-downgrade-ack').checked=false;updateConfirmation();
      $('update-review-title').textContent=`刷入 ${prepared.tag} / ${prepared.revision}`;
      $('update-review-hint').textContent=$('update-fw-choice').disabled?'当前接收器不支持 USB 刷写或未连接；仍可更新配置工具或下载所选固件包。':
        firmwareRevision(prepared.revision)===firmwareRevision(getReceiver().firmware)&&(prepared.firmware_build||'')===(/\bu1-a\d+\b/.exec(getReceiver().firmware)?.[0]||'')?'将重新刷入当前版本。固件写入备用区并校验后重启，请保持 USB 连接。':'将刷入所选固件，写入备用区并校验后重启。配置工具仅在有新版本时提供升级，请保持 USB 连接。';
      message('更新包校验通过，等待确认。');$('update-dialog').showModal();
    }catch(error){message(error.message);throw error;}
    finally{checking=false;render();}
  });
  $('update-dialog-close').onclick=()=>$('update-dialog').close();
  for(const id of ['update-fw-choice','update-app-choice','update-downgrade-ack'])$(id).onchange=updateConfirmation;
  $('update-download').onclick=async()=>{
    try{const bytes=await request('package?id='+encodeURIComponent(prepared.id),{binary:true});
      const url=URL.createObjectURL(new Blob([bytes],{type:'application/zip'})),a=document.createElement('a');
      a.href=url;a.download=`ds5dongle-switch-pro-lctech616-fs-${prepared.tag}.zip`;a.click();setTimeout(()=>URL.revokeObjectURL(url),1000);
    }catch(error){message(error.message);}
  };
  $('update-cancel').onclick=()=>controller?.abort();
  $('update-confirm').onclick=()=>{
    updateConfirmation();if($('update-confirm').disabled)return;
    const installFirmware=$('update-fw-choice').checked&&!$('update-fw-choice').disabled,installApp=$('update-app-choice').checked&&!$('update-app-choice').disabled;
    if(!installFirmware&&!installApp)return;
    const operation=prepared;
    $('update-dialog').close();
    run(async()=>{
      installing=true;controller=new AbortController();render();$('update-progress').hidden=false;
      try{
        if(installFirmware){
          const receiver=getReceiver();
          if(!receiver.device||!receiver.ota)throw Error('接收器已断开或不支持升级，请重新连接');
          const image=await request('firmware?id='+encodeURIComponent(operation.id),{binary:true});
          $('update-cancel').hidden=false;
          await uploadFirmware(receiver.device,image,operation,{signal:controller.signal,progress:(phase,value)=>{
            $('update-progress').value=phase==='erase'?0:phase==='write'?Math.round(value*90):phase==='verify'?95:99;
            const labels={erase:'准备备用固件区…',write:`正在传输固件 ${Math.round(value*100)}%`,verify:'正在回读校验固件…',activate:'正在切换固件并重启…'};
            message(labels[phase]);$('update-cancel').disabled=phase==='activate';
          }});
          $('update-cancel').hidden=true;message('固件已写入，正在等待接收器重新连接并核对版本…');
          await afterFirmware(operation.revision,operation.firmware_build||'');message('接收器固件升级完成。');
        }
        if(installApp){
          message('正在安装配置工具，完成后自动刷新…');
          try{await request('apply',{method:'POST',body:{id:operation.id}});}catch(error){if(error.httpStatus)throw error;}
          for(let attempt=0;attempt<45;attempt++){
            await delay(1000);
            let state;try{state=await request('state');}catch{}
            if(state?.update_error)throw Error(state.update_error);
            if(state?.version===(operation.tool_version||operation.tag.replace(/^v/,''))&&state.runtime_version===state.version){location.reload();return;}
          }
          throw Error('配置工具已安装；服务尚未恢复，请重新运行 start-config.cmd。');
        }
        $('update-progress').value=100;await check(true);
      }catch(error){message(error.message);throw error;}
      finally{installing=false;controller=null;$('update-cancel').hidden=true;$('update-cancel').disabled=false;render();}
    });
  };
  let automatic=true;try{automatic=localStorage.getItem('ds5-auto-update-check')!=='off';}catch{}
  $('update-auto').checked=automatic;
  $('update-auto').onchange=()=>{try{localStorage.setItem('ds5-auto-update-check',$('update-auto').checked?'on':'off');}catch{}if($('update-auto').checked)check(false);};
  if(automatic)check(false);else request('state').then(state=>{token=state.token;$('update-app-current').textContent=state.version;}).catch(()=>{});
  render();return {render};
}
