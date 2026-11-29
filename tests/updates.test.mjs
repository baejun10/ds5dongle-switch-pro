import test from 'node:test';
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {compareVersions,crc32,updateStatus,uploadFirmware,firmwareSupportsUpdate,firmwareDowngrade} from '../web/updates.js';

function fixture(){
  const image=new Uint8Array(4099);image.set([66,70,78,80]);image.set([70,67,70,71],8);
  for(let i=12;i<image.length;i++)image[i]=i&255;
  const meta={size:image.length,crc32:crc32(image),sha256:createHash('sha256').update(image).digest('hex'),update_protocol:1};
  const calls=[],stored=new Uint8Array(image.length);let state=0,received=0,total=0;
  const device={
    async sendFeatureReport(id,bytes){
      assert.equal(id,0xf6);assert.equal(bytes.length,63);calls.push(bytes.slice());
      const view=new DataView(bytes.buffer,bytes.byteOffset,bytes.byteLength);
      if(bytes[0]===0x23){state=0;received=total=0;}
      if(bytes[0]===0x20){assert.deepEqual([...bytes.slice(1,8)],[68,83,53,85,1,1,1]);total=view.getUint32(8,true);assert.equal(view.getUint32(12,true),meta.crc32);state=2;}
      if(bytes[0]===0x21){const offset=view.getUint32(1,true);if(offset<received)assert.deepEqual(stored.slice(offset,offset+bytes[5]),bytes.slice(6,6+bytes[5]));else{assert.equal(offset,received);stored.set(bytes.slice(6,6+bytes[5]),offset);received+=bytes[5];}}
      if(bytes[0]===0x22){assert.deepEqual(stored,image);state=4;}
      if(bytes[0]===0x24){assert.equal(state,4);state=5;}
    },
    async receiveFeatureReport(id){assert.equal(id,0xf9);const bytes=new Uint8Array(64);bytes[0]=id;bytes[3]=state;const v=new DataView(bytes.buffer);v.setUint32(4,received,true);v.setUint32(8,total,true);return new DataView(bytes.buffer);}
  };
  return {image,meta,device,calls};
}
test('update versions compare numerically and final outranks alpha',()=>{
  assert.equal(compareVersions('v0.1.0-alpha.16','0.1.0-alpha.9'),1);
  assert.equal(compareVersions('0.1.0','0.1.0-alpha.99'),1);
  assert.equal(compareVersions('0.1.0-alpha.16','0.1.0-alpha.16'),0);
  assert.throws(()=>compareVersions('../evil','0.1.0'));
});
test('OTA legacy bytes retain offsets even in a sliced report',()=>{
  const bytes=new Uint8Array(30),v=new DataView(bytes.buffer);bytes[7]=2;v.setUint32(8,123,true);v.setUint32(12,456,true);
  assert.deepEqual(updateStatus(bytes.subarray(5)),{state:2,received:123,total:456});
  assert.throws(()=>updateStatus(bytes.subarray(0,10)));
  assert.equal(crc32(new TextEncoder().encode('123456789')),0xcbf43926);
});
test('USB upload validates digest, handles final partial chunk, verifies before activation',async()=>{
  const f=fixture(),phases=[];
  await uploadFirmware(f.device,f.image,f.meta,{progress:p=>phases.push(p),pollMs:0});
  assert.equal(f.calls[0][0],0x23);assert.deepEqual(f.calls.slice(-2).map(x=>x[0]),[0x22,0x24]);
  assert.equal(f.calls.filter(x=>x[0]===0x21).length,Math.ceil(f.image.length/57));
  assert.equal(phases.at(-1),'activate');
});
test('wrong checksum or protocol cannot send any flash commands',async()=>{
  for(const change of [{crc32:0},{sha256:'0'.repeat(64)},{update_protocol:0}]){
    const f=fixture();await assert.rejects(uploadFirmware(f.device,f.image,{...f.meta,...change}));assert.equal(f.calls.length,0);
  }
});
test('lost USB acknowledgement retransmits identical offset without duplicating data',async()=>{
  const f=fixture(),original=f.device.receiveFeatureReport;let lost=false;
  f.device.receiveFeatureReport=async id=>{if(!lost&&f.calls.at(-1)?.[0]===0x21){lost=true;throw Error('lost USB ACK');}return original(id);};
  await uploadFirmware(f.device,f.image,f.meta,{sleep:async()=>{}});
  assert.equal(f.calls.filter(x=>x[0]===0x21).length,Math.ceil(f.image.length/57)+1);
  assert.equal(f.calls.at(-1)[0],0x24);
});
test('historical firmware transport is independent from the target updater capability',async()=>{
  assert.equal(firmwareDowngrade({tag:'v0.1.0-alpha.1',revision:'r0'},'LCT616-DS5 3.18 Pro-dev1 r0 u1-a2'),true);
  assert.equal(firmwareDowngrade({tag:'v0.1.0-alpha.2',revision:'r0'},'LCT616-DS5 3.18 Pro-dev1 r0 u1-a1'),false);
  assert.equal(firmwareSupportsUpdate('LCT616-DS5 3.18 Pro-dev1 r0 u1-a1'),true);
  assert.equal(firmwareSupportsUpdate('LCT616-DS5 3.18H Pro-dev1 r15 u1-a15'),false);
  const f=fixture();await uploadFirmware(f.device,f.image,{...f.meta,update_protocol:0,transfer_protocol:1});
  assert.equal(f.calls.at(-1)[0],0x24);
});
test('cancel or receiver verification failure never activates',async()=>{
  const f=fixture(),controller=new AbortController();
  await assert.rejects(uploadFirmware(f.device,f.image,f.meta,{signal:controller.signal,progress:phase=>{if(phase==='write')controller.abort();}}),/取消/);
  assert.equal(f.calls.some(x=>x[0]===0x24),false);assert.equal(f.calls.at(-1)[0],0x23);
  const g=fixture(),original=g.device.receiveFeatureReport;
  g.device.receiveFeatureReport=async id=>{const value=await original(id);if(g.calls.at(-1)?.[0]===0x22)value.setUint8(3,0x85);return value;};
  await assert.rejects(uploadFirmware(g.device,g.image,g.meta),/校验/);
  assert.equal(g.calls.some(x=>x[0]===0x24),false);
});
