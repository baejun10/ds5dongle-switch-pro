const {chromium}=require(process.env.PLAYWRIGHT_MODULE||'playwright');
const assert=require('node:assert/strict');
const {createHash}=require('node:crypto');
(async()=>{
  const browser=await chromium.launch({channel:process.env.PLAYWRIGHT_CHANNEL||(process.platform==='win32'?'msedge':undefined),headless:true});
  const page=await browser.newPage({viewport:{width:1280,height:960}}),errors=[];
  page.on('pageerror',error=>errors.push(error.message));
  const {crc32}=await import('../web/updates.js');
  const image=new Uint8Array(4100);image.set([66,70,78,80]);image.set([70,67,70,71],8);
  const meta={id:'fixture-update',tag:'v0.1.0-alpha.17',revision:'r17',size:image.length,crc32:crc32(image),sha256:createHash('sha256').update(image).digest('hex'),update_protocol:1,transfer_protocol:1};
  let applied=false,prepared=0,mode='online';
  await page.route('**/api/updates/**',async route=>{
    const path=new URL(route.request().url()).pathname;
    if(mode==='offline'&&path.endsWith('/check'))return route.fulfill({status:502,json:{error:'网络不可用'}});
    if(path.endsWith('/state'))return route.fulfill({json:{token:'fixture-token',version:applied?'0.1.0-alpha.17':'0.1.0-alpha.16',runtime_version:applied?'0.1.0-alpha.17':'0.1.0-alpha.16'}});
    assert.equal(route.request().headers()['x-ds5-update-token'],'fixture-token');
    if(path.endsWith('/versions'))return route.fulfill({json:{versions:[17,16,15,1].map(n=>({tag:'v0.1.0-alpha.'+n,available:true}))}});
    if(path.endsWith('/release')){const tag=new URL(route.request().url()).searchParams.get('tag');const n=Number(tag.split('.').at(-1));return route.fulfill({json:{tag,revision:n===1?'r0':'r'+n,app_update:false,notes:'Selected release '+tag,url:'https://github.com/infinitytom/ds5dongle-switch-pro/releases/tag/'+tag}});}
    if(path.endsWith('/check'))return route.fulfill({json:{tag:meta.tag,revision:'r17',version:'0.1.0-alpha.17',current:applied?'0.1.0-alpha.17':'0.1.0-alpha.16',app_update:!applied,notes:'Fixture update notes',url:'https://github.com/infinitytom/ds5dongle-switch-pro/releases/tag/'+meta.tag}});
    if(path.endsWith('/prepare')){++prepared;const tag=route.request().postDataJSON().tag;const n=Number(tag.split('.').at(-1));return route.fulfill({json:{...meta,tag,revision:n===1?'r0':'r'+n,firmware_build:n===1?'u1-a1':'',update_protocol:n===15?0:1,app_update:n===17&&!applied}});}
    if(path.endsWith('/firmware'))return route.fulfill({body:Buffer.from(image),contentType:'application/octet-stream'});
    if(path.endsWith('/apply')){applied=true;return route.fulfill({json:{version:meta.tag,restart:true}});}
    return route.fulfill({status:404,json:{error:'unknown fixture endpoint'}});
  });
  await page.addInitScript(()=>{
    const cfg=new Uint8Array(63);cfg[0]=2;new DataView(cfg.buffer).setFloat32(1,1.2,true);cfg[5]=cfg[6]=100;cfg[7]=2;cfg[8]=30;cfg[11]=64;cfg[12]=3;cfg[26]=3;cfg[27]=8;
    window.updateWrites=[];window.ota={state:0,received:0,total:0};
    const device={opened:false,vendorId:0x057e,productId:0x2009,productName:'DS5 update fixture',collections:[{featureReports:[{reportId:0xf7}]}],
      async open(){this.opened=true},async close(){this.opened=false},
      async receiveFeatureReport(id){
        let bytes=new Uint8Array(64);bytes[0]=id;
        if(id===0xf7){bytes.set(cfg,1);if(localStorage.getItem('fixture-fw')?.includes('u1'))bytes=bytes.slice(0,30);}
        if(id===0xf8){const revision=window.legacyUpdateFixture?'r15':localStorage.getItem('fixture-fw')||'r16';bytes.set(new TextEncoder().encode('LCT616-DS5 3.18 Pro-dev1 '+revision),1);}
        if(id===0xf9){bytes[3]=window.ota.state;const v=new DataView(bytes.buffer);v.setUint32(4,window.ota.received,true);v.setUint32(8,window.ota.total,true);bytes[12]=80;bytes[14]=0xd5;bytes[15]=2;bytes[16]=3;bytes[17]=1;bytes[18]=0x30;bytes[19]=1;bytes[52]=window.legacyUpdateFixture?127:255;if(!window.legacyUpdateFixture&&localStorage.getItem('fixture-fw')?.includes('u1')){bytes[2]=0xc0;bytes=bytes.slice(0,14);}}
        if(id===0xfa){bytes[1]=0xa8;bytes[2]=1;}
        if(id===0xfb){bytes=new Uint8Array(127);bytes[0]=id;}
        return new DataView(bytes.buffer);
      },
      async sendFeatureReport(id,p){
        if(id!==0xf6)return;window.updateWrites.push([...p]);const v=new DataView(p.buffer,p.byteOffset,p.byteLength);
        if(p[0]===0x23)window.ota={state:0,received:0,total:0};
        if(p[0]===0x20)window.ota={state:2,received:0,total:v.getUint32(8,true)};
        if(p[0]===0x21)window.ota.received+=p[5];
        if(p[0]===0x22)window.ota.state=4;
        if(p[0]===0x24){localStorage.setItem('fixture-fw',window.fixtureTargetRevision||'r17');window.ota.state=5;}
      }};
    Object.defineProperty(navigator,'hid',{value:{async getDevices(){return [device]},async requestDevice(){return [device]},addEventListener(){}}});
  });
  await page.goto(process.env.TEST_URL||'http://127.0.0.1:8765');
  await page.waitForFunction(()=>!document.getElementById('save').disabled);
  await page.locator('#update-open').click();
  await page.waitForFunction(()=>!document.getElementById('update-review').disabled);
  assert.equal(await page.locator('#update-app-current').innerText(),'0.1.0-alpha.16');
  await page.screenshot({path:'build-tests/updates-r16-desktop.png',fullPage:true});
  await page.locator('#update-review').click();
  await page.waitForFunction(()=>document.getElementById('update-dialog').open);
  assert.equal(prepared,1);assert.equal(await page.evaluate(()=>window.updateWrites.length),0,'downloads cannot flash before confirmation');
  assert.equal(await page.locator('#update-fw-choice').isChecked(),true);
  await page.locator('#update-confirm').click();
  await page.waitForFunction(()=>document.getElementById('update-app-current').textContent==='0.1.0-alpha.17',{},{timeout:30000});
  assert.equal(applied,true);assert.equal(await page.evaluate(()=>localStorage.getItem('fixture-fw')),'r17');
  await page.locator('.nav-item[data-view="updates"]').click();
  await page.locator('#update-version').selectOption('v0.1.0-alpha.16');
  await page.waitForFunction(()=>document.getElementById('update-message').textContent.includes('已选择'));
  await page.locator('#update-review').click();await page.waitForFunction(()=>document.getElementById('update-dialog').open);
  assert.equal(await page.locator('#update-confirm').isDisabled(),true,'downgrade requires explicit acknowledgement');
  await page.locator('#update-downgrade-ack').check();
  await page.evaluate(()=>{window.fixtureTargetRevision='r16';});
  await page.locator('#update-confirm').click();
  await page.waitForFunction(()=>document.getElementById('update-message').textContent.includes('升级完成'));
  assert.equal(await page.evaluate(()=>localStorage.getItem('fixture-fw')),'r16');
  await page.locator('#update-review').click();await page.waitForFunction(()=>document.getElementById('update-dialog').open);
  assert.equal(await page.locator('#update-confirm').isDisabled(),false,'same revision can be reinstalled');
  assert.equal(await page.locator('#update-downgrade-row').isVisible(),false);
  await page.locator('#update-dialog-close').click();
  await page.locator('#update-version').selectOption('v0.1.0-alpha.15');
  await page.waitForFunction(()=>document.getElementById('update-message').textContent.includes('已选择'));
  await page.locator('#update-review').click();await page.waitForFunction(()=>document.getElementById('update-dialog').open);
  assert.match(await page.locator('#update-downgrade-text').innerText(),/失去 USB/);
  assert.equal(await page.locator('#update-confirm').isDisabled(),true);
  await page.locator('#update-dialog-close').click();
  await page.locator('#update-version').selectOption('v0.1.0-alpha.1');
  await page.waitForFunction(()=>document.getElementById('update-message').textContent.includes('已选择'));
  await page.locator('#update-review').click();await page.waitForFunction(()=>document.getElementById('update-dialog').open);
  assert.equal(await page.locator('#update-fw-choice').isDisabled(),false,'r0 backport can be flashed');
  assert.doesNotMatch(await page.locator('#update-downgrade-text').innerText(),/失去 USB/);
  await page.locator('#update-downgrade-ack').check();
  await page.evaluate(()=>{window.fixtureTargetRevision='r0 u1-a1';});
  await page.locator('#update-confirm').click();await page.waitForFunction(()=>document.getElementById('update-message').textContent.includes('升级完成'));
  await page.locator('#update-version').selectOption('v0.1.0-alpha.16');
  await page.waitForFunction(()=>document.getElementById('update-message').textContent.includes('已选择'));
  await page.locator('#update-review').click();await page.waitForFunction(()=>document.getElementById('update-dialog').open);
  assert.equal(await page.locator('#update-fw-choice').isDisabled(),false,'early short status reports still expose backported OTA');
  await page.locator('#update-dialog-close').click();
  // Legacy firmware may update the computer tool, but cannot be flashed over
  // its nonexistent OTA channel. Offline discovery never blocks configuration.
  await page.evaluate(()=>{window.legacyUpdateFixture=true;});
  await page.locator('#refresh').click();await page.waitForFunction(()=>!document.getElementById('save').disabled);
  await page.locator('.nav-item[data-view="updates"]').click();
  await page.locator('#update-review').click();await page.waitForFunction(()=>document.getElementById('update-dialog').open);
  assert.equal(await page.locator('#update-fw-choice').isDisabled(),true);
  await page.locator('#update-dialog-close').click();mode='offline';
  await page.locator('#update-check').click();await page.waitForFunction(()=>document.getElementById('update-message').textContent.includes('离线配置'));
  assert.equal(await page.locator('#save').isDisabled(),false);
  await page.setViewportSize({width:390,height:844});
  await page.screenshot({path:'build-tests/updates-r16-mobile.png',fullPage:true});
  assert.equal(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth),true);
  assert.deepEqual(errors,[]);await browser.close();
  console.log('Updater browser: automatic prompt, review gate, firmware + app upgrade, legacy firmware, offline and mobile passed.');
})().catch(error=>{console.error(error);process.exit(1)});
