// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <string_view>

namespace ckgit {

// The script behind the search of a page (site.search), in two parts, both
// inline in the page like every script of ckdocs, so a site needs no script
// file and works under a policy that allows none.
//
// The first part answers queries from the index docs_search.hpp describes. It
// knows no page and no document: `ckdocsSearchEngine(load)` is given a function
// that loads a part of the index by its path, which makes it testable by
// itself (tests/search/docs_search_test.mjs). find(query) resolves to
//
//   {total, all, pages, page(from, count)}
//
// how many pages match, whether they hold every word of the query, their
// numbers in the index, and a function resolving to the results of some of them, best first: up to three
// per page, each {url, sub, title, heading, text} with the last three as lists
// of [text, matched].
//
// A page matches when each word of the query is found in it, in any of its
// sections: as it is, as the beginning of a longer word, or, when neither
// exists anywhere in the site, inside a word or as a word that is one or two
// letters different. Only if no page has them all do pages with some count.
// Words weigh by how rare they are and by where they stand: title, heading or
// tag, description, text.
inline constexpr std::string_view kDocsSearchEngineScript = R"JS(
window.ckdocsSearchEngine=function(load){
  var index=null,parts={},fold,plain;
  try{plain=new RegExp('[\\p{L}\\p{N}\\p{M}]','u')}catch(e){plain=/[^\u2000-\u2fff\u3000-\u3004]/}
  function part(name){
    var path=name==='index'?'index.js':index.id+'/'+name+'.js';
    if(!parts[path])parts[path]=load(path).then(function(data){
      if(name==='index')begin(data);
      return name.charAt(0)==='t'||name==='w'?wordsOf(data):data;
    }).catch(function(e){delete parts[path];throw e});
    return parts[path];
  }
  function begin(data){
    index=data;fold=new Map();
    data.fold.forEach(function(entry){var c=String.fromCodePoint(entry.codePointAt(0));fold.set(c,entry.slice(c.length))});
    Array.from(data.separators).forEach(function(c){fold.set(c,' ')});
    data.starts=[];data.total=0;
    data.sections.forEach(function(n){data.starts.push(data.total);data.total+=n});
  }
  function wordsOf(text){
    var list=[],before='';
    if(text)text.split(';').forEach(function(entry){
      var space=entry.indexOf(' '),end=space<0?entry.length:space;
      before=before.slice(0,parseInt(entry.charAt(0),36))+entry.slice(1,end);
      list.push([before,entry.slice(end+1)]);
    });
    return list;
  }
  function lastAtMost(list,value){var low=0,high=list.length;while(low<high){var mid=low+high>>1;if(list[mid]<=value)low=mid+1;else high=mid}return low-1}
  function isUnspaced(code){for(var i=0;i<index.unspaced.length;i+=2)if(code>=index.unspaced[i]&&code<=index.unspaced[i+1])return true;return false}
  function folded(c){
    if(c<'\x80')return /[0-9A-Za-z_]/.test(c)?c.toLowerCase():' ';
    if(fold.has(c))return fold.get(c);
    var low=c.toLowerCase();
    if(low===c)low=c.normalize('NFKD').replace(/[\u0300-\u036f]/g,'');
    return low!==c?Array.from(low).map(folded).join(''):plain.test(c)?c:' ';
  }
  function words(text,query){
    var out=[],run=[],kind='';
    function form(from,to){return run.slice(from,Math.min(to,from+index.longest)).map(function(c){return c.f}).join('')}
    function flush(){
      var n=run.length,first=run[0],i,j,forms;
      if(kind==='u'){
        for(i=0;i+1<n;i++)out.push({s:run[i].s,e:run[i+1].e,forms:[run[i].f+run[i+1].f]});
        if(!query||n===1)out.push({s:run[n-1].s,e:run[n-1].e,forms:[run[n-1].f]});
      }else if(kind==='l'){
        forms=[form(0,n)];
        for(i=0;i<n;i=j){
          if(run[i].t==='_'){j=i+1;continue}
          for(j=i+1;j<n&&run[j].t!=='_';j++){
            var a=run[j-1].t,b=run[j].t;
            if((a==='d')!==(b==='d')||(a==='l'&&b==='U')||(a==='U'&&b==='U'&&j+1<n&&run[j+1].t==='l'))break;
          }
          if(j-i>1&&(i>0||j<n))forms.push(form(i,j));
        }
        var end=run[n-1].e,sign=n===1&&/[a-z]/.test(first.f)?/^(\+\+|#)(?![0-9A-Za-z_])/.exec(text.slice(end,end+3)):null;
        if(sign){forms.unshift(forms[0]+sign[1]);end+=sign[1].length}
        out.push({s:first.s,e:end,forms:forms});
      }
      run=[];kind='';
    }
    for(var at=0;at<text.length;){
      var c=String.fromCodePoint(text.codePointAt(at)),next=at+c.length,k,f=c;
      if(c>='\x80'&&isUnspaced(c.codePointAt(0)))k='u';
      else{f=folded(c);k=f===''?'':f.indexOf(' ')<0?'l':' '}
      if(k){
        if(kind&&k!==kind)flush();
        if(k!==' '){kind=k;run.push({f:f,s:at,e:next,t:/^[A-Z]$/.test(c)?'U':/^[0-9]$/.test(c)?'d':c==='_'?c:'l'})}
      }
      at=next;
    }
    if(kind)flush();
    return out;
  }
  // The words of the index a word of the query stands for, each with how good
  // a match it is.
  function lookUp(word,whole){
    var last=lastAtMost(index.words,whole?word:word+'\uffff'),names=[];
    for(var i=Math.max(0,lastAtMost(index.words,word));i<=last;i++)names.push('t'+i);
    return Promise.all(names.map(part)).then(function(lists){
      var found=[];
      lists.forEach(function(list){list.forEach(function(entry){
        if(entry[0]===word)found.push([entry[0],1,entry[1]]);
        else if(!whole&&entry[0].slice(0,word.length)===word)found.push([entry[0],.35+.45*word.length/entry[0].length,entry[1]]);
      })});
      return found;
    });
  }
  // The Damerau-Levenshtein distance of two words, or more than `most`.
  function distance(a,b,most){
    if(Math.abs(a.length-b.length)>most)return most+1;
    var two=[],one=[],row,i,j;
    for(j=0;j<=b.length;j++)one.push(j);
    for(i=1;i<=a.length;i++){
      var least=i;row=[i];
      for(j=1;j<=b.length;j++){
        var same=a[i-1]===b[j-1],d=Math.min(row[j-1]+1,one[j]+1,one[j-1]+(same?0:1));
        if(i>1&&j>1&&a[i-1]===b[j-2]&&a[i-2]===b[j-1])d=Math.min(d,two[j-2]+1);
        row.push(d);if(d<least)least=d;
      }
      if(least>most)return most+1;
      two=one;one=row;
    }
    return one[b.length];
  }
  function similar(word){
    if(word.length<4)return Promise.resolve([]);
    return part('w').then(function(list){
      var most=word.length<8?1:2,near=[];
      list.forEach(function(entry){
        var other=entry[0],d;
        if(other.indexOf(word)>=0)near.push([other,.3]);
        else if((d=distance(word,other,most))<=most)near.push([other,.3/d]);
      });
      near.sort(function(a,b){return b[1]-a[1]||a[0].length-b[0].length});
      return Promise.all(near.slice(0,30).map(function(one){return lookUp(one[0],true).then(function(found){return found.map(function(f){return [f[0],one[1],f[2]]})})}));
    }).then(function(lists){return [].concat.apply([],lists)});
  }
  function resolve(word){
    var form=word.forms[0],short=form.length<2&&form<'\x80';
    return lookUp(form,short).then(function(found){
      // Umlauts written out: "ueber" for "über".
      var plainer=form.replace(/([aou])e/g,'$1');
      if(plainer===form)return found;
      return lookUp(plainer,true).then(function(more){return found.concat(more.map(function(f){return [f[0],.9,f[2]]}))});
    }).then(function(found){
      if(found.length||word.forms.length<2)return found.length?[{form:form,found:found}]:similar(form).then(function(near){return [{form:form,found:near}]});
      return Promise.all(word.forms.slice(1).map(function(f){return resolve({forms:[f]})})).then(function(lists){return [].concat.apply([],lists)});
    });
  }
  var kField=[1,2.5,5,9],kImpact=[.45,.8,1.2,1.6];
  function rank(terms){
    var pages=new Map();
    terms.forEach(function(term,number){
      var hits=new Map();
      term.found.forEach(function(found){
        var after=0,each=/([A-P])([0-9a-z]*)/g,m;
        while((m=each.exec(found[2]))){
          var weight=m[1].charCodeAt(0)-65,section=after+(m[2]?parseInt(m[2],36):0),score=found[1]*kField[weight>>2]*kImpact[weight&3];
          after=section+1;
          if(!(hits.get(section)>=score))hits.set(section,score);
        }
      });
      var rare=Math.log(1+index.total/(1+hits.size));
      hits.forEach(function(score,section){
        var number_=lastAtMost(index.starts,section),page=pages.get(number_);
        if(!page)pages.set(number_,page={number:number_,best:[],sections:new Map()});
        score*=rare;
        page.best[number]=Math.max(page.best[number]||0,score);
        page.sections.set(section,(page.sections.get(section)||0)+score);
      });
    });
    var list=[],most=0;
    pages.forEach(function(page){
      page.words=0;page.score=0;
      page.best.forEach(function(score){page.words++;page.score+=score});
      page.score+=.3*Math.max.apply(null,Array.from(page.sections.values()));
      most=Math.max(most,page.words);
      list.push(page);
    });
    if(most===terms.length)list=list.filter(function(page){return page.words===most});
    list.sort(function(a,b){return b.words-a.words||b.score-a.score||a.number-b.number});
    return {list:list,all:most===terms.length};
  }
  // `text` as [text, matched] pairs: all of it, or the stretch of about
  // `room` characters that holds the most words of the query.
  function marked(text,matched,room){
    var found=[],from=0,to=text.length,out=[],at;
    if(!text)return {parts:[],run:0};
    var run=0,longest=0,before=-1;
    words(text).forEach(function(word,position){
      var number=-1;
      word.forms.forEach(function(form){if(number<0&&matched.has(form))number=matched.get(form)});
      if(number<0)return;
      run=before===position-1&&found.length&&number===found[found.length-1].n+1?run+1:1;
      longest=Math.max(longest,run);before=position;
      found.push({s:word.s,e:word.e,n:number,run:run});
    });
    if(room&&text.length>room){
      var best=-1,start=0;
      found.forEach(function(first,i){
        var seen={},value=0;
        for(var j=i;j<found.length&&found[j].e<=first.s+room*.8;j++){value+=(seen[found[j].n]?.1:1)+(found[j].run>1?.5:0);seen[found[j].n]=1}
        if(value>best){best=value;start=first.s}
      });
      from=Math.max(0,Math.min(start-Math.floor(room*.2),text.length-room));
      if(from>0){at=text.indexOf(' ',from);from=at>=0&&at<start?at+1:start}
      to=Math.min(text.length,from+room);
      if(to<text.length){at=text.lastIndexOf(' ',to);if(at>from+room*.6)to=at;else if(/[\ud800-\udbff]/.test(text.charAt(to-1)))to--}
    }
    function push(a,b,m){if(b>a){var last=out[out.length-1];if(last&&last[1]===m)last[0]+=text.slice(a,b);else out.push([text.slice(a,b),m])}}
    at=from;
    found.forEach(function(word){
      if(word.e<=at||word.s>=to)return;
      var s=Math.max(word.s,at),e=Math.min(word.e,to);
      push(at,s,false);push(s,e,true);at=e;
    });
    push(at,to,false);
    if(from>0)out.unshift(['\u2026 ',false]);
    if(to<text.length)out.push([' \u2026',false]);
    return {parts:out,run:longest};
  }
  function resultsOf(pages,terms){
    var matched=new Map();
    terms.forEach(function(term,number){term.found.forEach(function(found){if(!matched.has(found[0]))matched.set(found[0],number)})});
    return Promise.all(pages.map(function(page){return part('d'+lastAtMost(index.pages,page.number))})).then(function(lists){
      var shown=pages.map(function(page,i){
        var data=lists[i][page.number-index.pages[lastAtMost(index.pages,page.number)]],first=index.starts[page.number],run=0;
        var hits=Array.from(page.sections.entries()).sort(function(a,b){return b[1]-a[1]||a[0]-b[0]});
        hits=hits.filter(function(hit){return hit[1]>=.4*hits[0][1]}).slice(0,3).map(function(hit,rank){
          var section=data[4][hit[0]-first],text=marked(section[2],matched,200),heading=marked(section[1],matched),title=marked(data[0],matched),about=marked(data[2],matched,200);
          run=Math.max(run,text.run,heading.run,title.run,about.run);
          var own=!section[0],matches=function(m){return m.parts.some(function(p){return p[1]})};
          if(own&&!matches(text)&&data[3].length){var tags=marked(data[3].join(', '),matched);if(matches(tags))text=tags;}
          if(own&&about.parts.length&&(matches(about)||!matches(text)))text=about;
          return {url:data[1]+(section[0]?'#'+encodeURIComponent(section[0]):''),sub:rank>0,title:title.parts,heading:heading.parts,text:text.parts};
        });
        return {page:page,hits:hits,score:page.score*(terms.length>1&&run>1?1+.6*(run-1)/(terms.length-1):1)};
      });
      // The words next to each other, in the order of the query, count more.
      shown.sort(function(a,b){return b.page.words-a.page.words||b.score-a.score||a.page.number-b.page.number});
      return [].concat.apply([],shown.map(function(one){return one.hits}));
    });
  }
  function find(query,again){
    return part('index').then(function(){
      var seen={},asked=words(query,true).filter(function(word){var form=word.forms[0];if(seen['$'+form])return false;return seen['$'+form]=true}).slice(0,12);
      if(!asked.length)return {total:0,all:true,empty:true,pages:[],page:function(){return Promise.resolve([])}};
      return Promise.all(asked.map(resolve)).then(function(lists){
        var terms=[].concat.apply([],lists),ranked=rank(terms);
        return {total:ranked.list.length,all:ranked.all,pages:ranked.list.map(function(page){return page.number}),page:function(from,count){return resultsOf(ranked.list.slice(from,from+count),terms)}};
      });
    }).catch(function(error){
      // The site was published anew since the index was read.
      if(again)throw error;
      parts={};index=null;
      return find(query,true);
    });
  }
  return {find:function(query){return find(query,false)},words:function(text,query){return part('index').then(function(){return words(text,query)})}};
};
)JS";

// The second part is the search box: a button in the header that opens a
// panel below it with the input and its results. The input is a combobox and
// the results its listbox, so a screen reader follows the arrow keys without
// the focus leaving the input; a status line says how many pages were found.
inline constexpr std::string_view kDocsSearchScript = R"JS(
(function(){
  var input=document.getElementById('ckdocs-search');
  if(!input||!window.Promise||!window.Map||!String.fromCodePoint)return;
  var ac=window.__ckdocsAbort||(window.AbortController?(window.__ckdocsAbort=new AbortController()):null),sig=ac?ac.signal:undefined,sigOpt=sig?{signal:sig}:false;
  var form=input.closest('form'),toggle=form.querySelector('.search-toggle'),panel=form.querySelector('.search-panel');
  var results=form.querySelector('.search-results'),status=form.querySelector('.search-status'),more=form.querySelector('.search-more');
  var base=input.getAttribute('data-index').replace(/[^\/]*$/,''),root=base.replace(/[^\/]+\/$/,''),count=20;
  var label=function(name){return input.getAttribute('data-'+name+'-label')||''};
  toggle.hidden=false;
  // A web server is asked for a part as data. Where that is not allowed, for a
  // page opened as a file, the part is loaded as the script it is.
  function load(path){
    var url=base+path;
    return (window.fetch&&location.protocol!=='file:'?fetch(url,{cache:path==='index.js'?'no-cache':'default'}).then(function(r){
      if(!r.ok)throw new Error(r.status);
      return r.text();
    }).then(function(text){return JSON.parse(text.slice(text.indexOf('(')+1,text.lastIndexOf(')')))[1]}):Promise.reject(new Error('file'))).catch(function(){
      return new Promise(function(done,fail){
        var name=path.replace(/^.*\/|\.js$/g,''),script=document.createElement('script'),got=null,receive=window.ckdocsSearch;
        window.ckdocsSearch=function(part){if(part[0]===name)got=part;else if(receive)receive(part)};
        script.onload=function(){script.remove();if(got)done(got[1]);else fail(new Error(path))};
        script.onerror=function(){script.remove();fail(new Error(path))};
        script.src=url;document.head.appendChild(script);
      });
    });
  }
  var engine=null,found=null,shown=0,asked='',turn=0,active=-1,timer=0,waiting=false;
  function options(){return results.querySelectorAll('.search-result')}
  function setActive(next){
    var items=options();
    active=items.length?Math.max(-1,Math.min(next,items.length-1)):-1;
    for(var i=0;i<items.length;i++){items[i].classList.toggle('is-active',i===active);items[i].setAttribute('aria-selected',String(i===active))}
    if(active<0)input.removeAttribute('aria-activedescendant');
    else{input.setAttribute('aria-activedescendant',items[active].id);if(items[active].scrollIntoView)items[active].scrollIntoView({block:'nearest'})}
  }
  function clear(){results.textContent='';results.hidden=true;more.hidden=true;input.setAttribute('aria-expanded','false');shown=0;setActive(-1)}
  function fill(node,parts){parts.forEach(function(part){
    if(!part[1]){node.appendChild(document.createTextNode(part[0]));return}
    var mark=document.createElement('mark');mark.textContent=part[0];node.appendChild(mark);
  })}
  function add(hit){
    var link=document.createElement('a'),title=document.createElement('b'),text=document.createElement('span');
    link.className='search-result'+(hit.sub?' search-sub':'');link.id='ckdocs-search-'+options().length;
    link.setAttribute('role','option');link.setAttribute('aria-selected','false');link.tabIndex=-1;link.href=root+hit.url;
    if(!hit.sub)fill(title,hit.title);
    if(hit.heading.length){if(!hit.sub)title.appendChild(document.createTextNode(' \u203a '));fill(title,hit.heading)}
    fill(text,hit.text);link.appendChild(title);link.appendChild(text);results.appendChild(link);
  }
  function show(mine){
    if(waiting||!found||shown>=found.total)return Promise.resolve();
    waiting=true;
    var first=options().length,from=shown;
    return found.page(from,count).then(function(hits){
      waiting=false;
      if(mine!==turn)return;
      if(from===0)results.textContent='';
      hits.forEach(add);shown=Math.min(found.total,from+count);
      results.hidden=!hits.length;more.hidden=shown>=found.total;
      input.setAttribute('aria-expanded',String(!!hits.length));
      return first;
    },function(e){waiting=false;throw e});
  }
  function render(){
    var query=input.value.trim();
    if(query===asked)return;
    asked=query;
    var mine=++turn;
    if(!query){clear();status.textContent='';return}
    engine=engine||window.ckdocsSearchEngine(load);
    engine.find(query).then(function(answer){
      if(mine!==turn)return;
      found=answer;shown=0;waiting=false;setActive(-1);
      if(answer.empty){clear();status.textContent='';return}
      if(!answer.total){clear();status.textContent=label('empty');return}
      return show(mine).then(function(){
        if(mine===turn)status.textContent=(answer.total===1?label('one'):label('count').replace('{count}',answer.total))+(answer.all?'':' '+label('some'));
      });
    }).catch(function(){if(mine===turn){clear();asked='';status.textContent=label('error')}});
  }
  function open(){
    panel.hidden=false;toggle.setAttribute('aria-expanded','true');toggle.setAttribute('aria-label',toggle.getAttribute('data-close-label'));
    input.focus();input.select();render();
  }
  function close(focus){
    if(panel.hidden)return;
    panel.hidden=true;toggle.setAttribute('aria-expanded','false');toggle.setAttribute('aria-label',toggle.getAttribute('data-open-label'));
    setActive(-1);if(focus)toggle.focus();
  }
  toggle.addEventListener('click',function(){if(panel.hidden)open();else close(true)});
  more.addEventListener('click',function(){show(turn).then(function(first){if(first!==undefined){setActive(first);input.focus()}})});
  document.addEventListener('keydown',function(event){
    if((event.metaKey||event.ctrlKey)&&event.key.toLowerCase()==='k'){event.preventDefault();open()}
    else if(event.key==='Escape'&&!panel.hidden){event.preventDefault();close(true)}
  },sigOpt);
  input.addEventListener('input',function(){clearTimeout(timer);timer=setTimeout(render,90)});
  input.addEventListener('keydown',function(event){
    var items=options();
    if(event.isComposing)return;
    if(event.key==='ArrowDown'){
      event.preventDefault();
      if(active===items.length-1&&!more.hidden)show(turn).then(function(){setActive(active+1)});
      else setActive(active===items.length-1?0:active+1);
    }else if(event.key==='ArrowUp'){event.preventDefault();setActive(active<=0?items.length-1:active-1)}
    else if(event.key==='Enter'){event.preventDefault();var chosen=items[active<0?0:active];if(chosen)chosen.click();else{clearTimeout(timer);render()}}
  });
  results.addEventListener('click',function(event){if(event.target.closest('.search-result')&&!event.metaKey&&!event.ctrlKey&&!event.shiftKey)close(false)});
  document.addEventListener('click',function(event){if(!panel.hidden&&!form.contains(event.target))close(false)},sigOpt);
})();
)JS";

}  // namespace ckgit
