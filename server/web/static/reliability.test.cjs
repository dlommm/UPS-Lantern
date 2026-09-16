const {test} = require('node:test');
const assert = require('node:assert/strict');
const {freshness, batteryTrend, sampleAt} = require('./reliability.js');
const now = Date.parse('2026-09-15T12:00:00Z');
test('reachable host cannot disguise missing UPS or old readings', () => {
 const d = {online:true,last_seen:new Date(now).toISOString(),health:{}};
 assert.equal(freshness(d,now),'unknown');
 d.health={ups_attached:false}; assert.equal(freshness(d,now),'disconnected');
 d.health={ups_attached:true,last_usb_read_age_s:10}; assert.equal(freshness(d,now),'fresh');
 assert.equal(freshness(d,now+181000),'offline');
 d.health.ups_stale=true; assert.equal(freshness(d,now),'stale');
});
test('legacy firmware keeps available telemetry visible', () => {
 const d={online:true,last_seen:new Date(now).toISOString(),health:{},live:{ac_present:1,output_watts:125}};
 assert.equal(freshness(d,now),'legacy');
 delete d.live;
 assert.equal(freshness(d,now),'unknown');
});
test('battery comparison requires recent charge and similar load', () => {
 const xs=[1000,87400,173800];
 const runtime={xs,ys:[1200,600,1000]},charge={xs,ys:[100,100,100]},load={xs,ys:[55,105,55]};
 const r=batteryTrend(runtime,charge,load);
 assert.equal(r.percent,83); assert.equal(r.samples,2); assert.equal(r.watts,50);
 assert.equal(batteryTrend(runtime,{xs:[],ys:[]},load),null);
 assert.equal(sampleAt(charge,2000),null);
 assert.equal(batteryTrend(runtime,charge,load,'1970-01-04'),null);
});
