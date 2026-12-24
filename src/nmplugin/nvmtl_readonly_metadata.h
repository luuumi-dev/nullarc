/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

static NSData *nvmtl_preserve_readonly_metadata(NSData *input) {
    const uint32_t *w=input.bytes; size_t n=input.length/4;
    if(input.length%4||n<5||w[0]!=0x07230203||!w[3]||w[3]>4194304)return input;
    uint32_t bound=w[3],next=bound; size_t firsttype=0,firstfn=0;
    uint32_t *typeoff=calloc(bound,4);
    uint8_t *readonly=calloc(bound,1),*badst=calloc(bound,1),*badroot=calloc(bound,1);
    uint32_t *replacement=calloc(bound,4);
    if(!typeoff||!readonly||!badst||!badroot||!replacement){free(typeoff);free(readonly);free(badst);free(badroot);free(replacement);return input;}
    BOOL valid=YES,logical=NO;
    for(size_t i=5;i<n;){uint32_t c=w[i]>>16,op=w[i]&65535;
        if(!c||i+c>n){valid=NO;break;}
        if(op==14&&c==3)logical=w[i+1]==0;
        if(op>=19&&op<=39&&c>=2&&w[i+1]<bound){typeoff[w[i+1]]=(uint32_t)i;if(!firsttype)firsttype=i;}
        if(op==54&&!firstfn)firstfn=i;
        if(op==71&&c==3&&w[i+1]<bound&&w[i+2]==24)readonly[w[i+1]]=1;
        i+=c;
    }
    if(valid&&logical&&firsttype&&firstfn){
        for(size_t j=5;j<firsttype;){uint32_t jc=w[j]>>16,jo=w[j]&65535;
            if(jo==74){for(uint32_t k=2;k<jc;k++)if(w[j+k]<bound)badst[w[j+k]]=1;}
            else if(jo==75){for(uint32_t k=2;k+1<jc;k+=2)if(w[j+k]<bound)badst[w[j+k]]=1;}
            else if((jo==332||jo==5632||jo==5633)&&jc>=3&&w[j+1]<bound){badst[w[j+1]]=1;}
            j+=jc;
        }
        for(size_t j=firstfn;j<n;){uint32_t jc=w[j]>>16,jo=w[j]&65535;
            for(uint32_t k=1;k<jc;k++){uint32_t id=w[j+k];
                if(id<bound&&readonly[id]&&!((jo==65||jo==66)&&k==3))badroot[id]=1;}
            j+=jc;
        }
        for(size_t j=firsttype;j<firstfn;){uint32_t jc=w[j]>>16,jo=w[j]&65535;
            if(jo==59&&jc>4&&w[j+4]<bound&&readonly[w[j+4]]&&w[j+4]!=w[j+2])badroot[w[j+4]]=1;
            j+=jc;
        }
    }
    size_t ann_cap=0,ann_len=0; uint32_t *ann=NULL;
    size_t ins_cap=0,ins_cnt=0;
    struct { size_t at; uint32_t so,ns,np; } *ins=NULL;
    unsigned changed=0; size_t extra_words=0;
    if(valid&&logical&&firsttype&&firstfn)for(size_t i=firsttype;i<firstfn;){uint32_t c=w[i]>>16,op=w[i]&65535;
        if(op==59&&c>=4&&w[i+2]<bound&&readonly[w[i+2]]&&!badroot[w[i+2]]&&w[i+3]==12&&w[i+1]<bound){
            uint32_t root=w[i+2],po=typeoff[w[i+1]],st=0,so=0;
            if(po&&(w[po]&65535)==32&&(w[po]>>16)==4&&w[po+2]==12&&w[po+3]<bound){st=w[po+3];so=typeoff[st];}
            if(so&&(w[so]&65535)==30&&!badst[st]){
                uint32_t ns=next++,np=next++,so_c=w[so]>>16,members=so_c-2;
                if(ins_cnt==ins_cap){size_t nc=ins_cap?ins_cap*2:8;void *p=realloc(ins,nc*sizeof *ins);if(!p){changed=0;break;}ins=p;ins_cap=nc;}
                ins[ins_cnt].at=i;ins[ins_cnt].so=so;ins[ins_cnt].ns=ns;ins[ins_cnt].np=np;ins_cnt++;
                replacement[root]=np; extra_words+=so_c+4;
                uint8_t *marked=members?calloc(members,1):NULL;
                for(size_t j=5;j<firsttype;){uint32_t jc=w[j]>>16,jo=w[j]&65535;
                    if((jo==71||jo==72)&&jc>=3&&w[j+1]==st){
                        if(ann_len+jc>ann_cap){size_t nc=ann_cap?ann_cap*2:64;while(nc<ann_len+jc)nc*=2;uint32_t *p=realloc(ann,nc*4);if(!p){free(marked);changed=0;goto done;}ann=p;ann_cap=nc;}
                        memcpy(ann+ann_len,w+j,jc*4); ann[ann_len+1]=ns; ann_len+=jc;
                        if(jo==72&&jc==4&&w[j+3]==24&&marked&&w[j+2]<members)marked[w[j+2]]=1;
                    }
                    j+=jc;
                }
                for(uint32_t member=0;member<members;member++)if(!marked||!marked[member]){
                    if(ann_len+4>ann_cap){size_t nc=ann_cap?ann_cap*2:64;while(nc<ann_len+4)nc*=2;uint32_t *p=realloc(ann,nc*4);if(!p){free(marked);changed=0;goto done;}ann=p;ann_cap=nc;}
                    ann[ann_len++]=(4u<<16)|72; ann[ann_len++]=ns; ann[ann_len++]=member; ann[ann_len++]=24;
                }
                free(marked); changed++;
            }
        }i+=c;
    }
done:;
    NSMutableData *out=nil;
    if(changed){
        size_t total=n+ann_len+extra_words;
        out=[NSMutableData dataWithLength:total*4];
        uint32_t *dst=(uint32_t *)out.mutableBytes; size_t pos=0;
        memcpy(dst,w,firsttype*4); pos+=firsttype;
        if(ann_len){memcpy(dst+pos,ann,ann_len*4); pos+=ann_len;}
        size_t ik=0;
        for(size_t i=firsttype;i<n;){uint32_t c=w[i]>>16,op=w[i]&65535;
            if(ik<ins_cnt&&ins[ik].at==i){
                uint32_t so_c=w[ins[ik].so]>>16;
                memcpy(dst+pos,w+ins[ik].so,so_c*4); dst[pos+1]=ins[ik].ns; pos+=so_c;
                dst[pos++]=(4u<<16)|32; dst[pos++]=ins[ik].np; dst[pos++]=12; dst[pos++]=ins[ik].ns;
                ik++;
            }
            memcpy(dst+pos,w+i,c*4);
            if(op==59&&c>=4&&w[i+2]<bound&&replacement[w[i+2]])dst[pos+1]=replacement[w[i+2]];
            pos+=c; i+=c;
        }
        dst[3]=next; nvlog("read-only metadata: preserved %u descriptor guarantees",changed);
    }
    free(ann);free(ins);free(typeoff);free(readonly);free(badst);free(badroot);free(replacement);return out?:input;
}
