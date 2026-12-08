#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
#include <array>
#if __has_include("TransientLibrary.h")
#include "TransientLibrary.h"
#else
#include "TransientSamples.h"
struct TransientData {const float* pcm; int frames;};
static constexpr TransientData transientLibrary[]={{snareClick1,138}};
#endif
#include <cmath>
#include <complex>
using namespace juce;
struct Coeff {
 double b0=1,b1=0,b2=0,a1=0,a2=0;
 static Coeff make(double sr,double f,double gain,double q,bool bp=false) {
 f=jlimit(10.0,sr*.475,f); double w=2*MathConstants<double>::pi*f/sr,c=std::cos(w),s=std::sin(w), A=std::pow(10.,gain/40), a=s/(2*q), k=2*std::sqrt(A)*a;
 double d=bp?1+a:(A+1)-(A-1)*c+k;
 if(bp)return {a/d,0,-a/d,-2*c/d,(1-a)/d};
 return {A*((A+1)+(A-1)*c+k)/d,-2*A*((A-1)+(A+1)*c)/d,A*((A+1)+(A-1)*c-k)/d,2*((A-1)-(A+1)*c)/d,((A+1)-(A-1)*c-k)/d};
 }
 double db(double sr,double f) const { auto z=std::polar(1.,-2*MathConstants<double>::pi*f/sr); return 20*std::log10(std::max(1e-8,std::abs((b0+b1*z+b2*z*z)/(1.+a1*z+a2*z*z)))); }
};
struct State { double z1=0,z2=0; float run(float x,const Coeff& c){double y=c.b0*x+z1;z1=c.b1*x-c.a1*y+z2;z2=c.b2*x-c.a2*y;return (float)y;} };
class Editor;
class Plugin final: public AudioProcessor {
public:
 AudioProcessorValueTreeState p;
 std::atomic<float> live{500},position{1},level{-100},outL{-100},outR{-100},wet{1},rate{48000};
 AudioBuffer<float> delay; int writePos=0, latency=0; double sr=48000; float flutterFloor=0; int retriggerRemaining=0; int activeSample=0; double samplePos=1e9; bool samplePending=false; int age=1000000000, onsetAge=0, eventPre=0; bool onsetTracking=false, previousMidi=false; bool armed=true; float detectorEnvelope=0; int triggerLamp=0; std::atomic<bool> triggerLit{false}; float mix=1; double smoothF=500; State shelf[2],det[2]; SmoothedValue<float> output;
 static StringArray sampleNames(){if constexpr (std::size(transientLibrary)==5) return {"Kick click 1","Kick click 2","SnareClick 1","SnareClick 2","Tom Click 1"}; return {"SnareClick 1"};}
 static AudioProcessorValueTreeState::ParameterLayout layout(){
 AudioProcessorValueTreeState::ParameterLayout l;
 auto f=[&](const char* id,const char* name,float lo,float hi,float step,float def,float skew=1){l.add(std::make_unique<AudioParameterFloat>(ParameterID{id,1},name,NormalisableRange<float>(lo,hi,step,skew),def));};
 f("lookahead","Lookahead ms",0,10,.1f,5);f("threshold","Threshold",-60,0,.1f,-24);f("hold","Hold",0,25,.1f,5);f("start","Start Hz",20,20000,1,8000,.3f);f("end","End Hz",20,20000,1,500,.3f);f("gain","Shelf dB",-24,24,.1f,-18);f("decay","Decay ms",50,3000,1,500,.5f);f("freq","SC Hz",20,20000,1,180,.3f);f("q","SC Q",.1f,20,.01f,4,.5f);f("output","Output dB",-60,18,.1f,0);
 f("recovery","Recovery ms",20,1000,1,200);f("retrigger","Retrigger ms",0,200,1,30);f("pitch","Pitch st",-12,12,0,0);f("transientLevel","Transient dB",-60,18,.1f,-12);l.add(std::make_unique<AudioParameterChoice>(ParameterID{"transientSample",1},"Transient Sample",sampleNames(),0));
 for(auto id:{"log","filter","external","midi","bypass","gate","transient","polarity","antiflutter"}) l.add(std::make_unique<AudioParameterBool>(ParameterID{id,1},id,String(id)=="log"||String(id)=="filter"||String(id)=="antiflutter"));
 return l;}
 Plugin():AudioProcessor(BusesProperties().withInput("Input",AudioChannelSet::stereo(),true).withOutput("Output",AudioChannelSet::stereo(),true).withInput("Sidechain",AudioChannelSet::stereo(),false)),p(*this,nullptr,"STATE",layout()){}
 float v(const char* id) const{return p.getRawParameterValue(id)->load();}
 bool isBusesLayoutSupported(const BusesLayout& l) const override {auto m=l.getMainInputChannelSet();auto sc=l.getChannelSet(true,1);return (m==AudioChannelSet::mono()||m==AudioChannelSet::stereo())&&m==l.getMainOutputChannelSet()&&(sc.isDisabled()||sc==AudioChannelSet::mono()||sc==AudioChannelSet::stereo());}
 void prepareToPlay(double s,int) override {sr=s;rate=(float)s;latency=roundToInt(sr*.010);delay.setSize(2,latency+1);delay.clear();flutterFloor=0;retriggerRemaining=0;samplePos=1e9;samplePending=false;writePos=0;setLatencySamples(latency);age=1000000000;onsetAge=0;eventPre=latency;onsetTracking=false;previousMidi=false;armed=true;detectorEnvelope=0;triggerLamp=0;triggerLit=false;mix=1;smoothF=v("end");for(auto& x:shelf)x={};for(auto& x:det)x={};output.reset(sr,.005);output.setCurrentAndTargetValue(Decibels::decibelsToGain(v("output")));}
 void releaseResources() override {}
 void processBlock(AudioBuffer<float>& b,MidiBuffer& midi) override {
 ScopedNoDenormals nd; auto main=getBusBuffer(b,true,0);auto sc=getBusBuffer(b,true,1);auto out=getBusBuffer(b,false,0);
 auto& input=v("external")>0?sc:main;
 auto bp=Coeff::make(sr,v("freq"),0,v("q"),true);float peak=0,pk[2]={};auto it=midi.cbegin();int h=roundToInt(sr*v("hold")*.001),d=jmax(1,roundToInt(sr*v("decay")*.001));int ahead=jlimit(0,latency,roundToInt(sr*v("lookahead")*.001));float start=v("start"),end=v("end"),g=v("gain"),th=Decibels::decibelsToGain(v("threshold"));bool log=v("log")>0,filter=v("filter")>0,mt=v("midi")>0,bypass=v("bypass")>0,gate=v("gate")>0;int fade=jmax(1,roundToInt(sr*.001));output.setTargetValue(Decibels::decibelsToGain(v("output")));
 if(mt!=previousMidi){flutterFloor=0;retriggerRemaining=0;samplePos=1e9;samplePending=false;armed=true;detectorEnvelope=0;onsetTracking=false;onsetAge=0;for(auto& x:det)x={};age=1000000000;previousMidi=mt;} const bool anti=v("antiflutter")>0;const float recovery=(float)std::exp(-std::log(100.0)/(sr*v("recovery")*.001));const float attack=(float)std::exp(-1.0/(sr*.0001)),release=(float)std::exp(-1.0/(sr*.005));for(int i=0;i<b.getNumSamples();++i){
 float a=0,raw=0;if(!mt)for(int c=0;c<input.getNumChannels();++c){float x=input.getSample(c,i);raw=jmax(raw,std::abs(x));float y=det[c].run(x,bp);a=jmax(a,std::abs(filter?y:x));}float coeff=a>detectorEnvelope?attack:release;detectorEnvelope=a+coeff*(detectorEnvelope-a);peak=jmax(peak,detectorEnvelope);
 if(!mt&&armed){if(raw<th*.1f && detectorEnvelope<th*.1f){onsetTracking=false;onsetAge=0;}else if(!onsetTracking){onsetTracking=true;onsetAge=0;}else if(onsetAge<latency)++onsetAge;} if(retriggerRemaining>0)--retriggerRemaining;if(!anti||mt)flutterFloor=0;else flutterFloor*=recovery;const float effectiveThreshold=jmax(th,flutterFloor);bool crossing=!mt&&armed&&detectorEnvelope>=effectiveThreshold;bool trig=crossing&&retriggerRemaining==0;if(crossing)armed=false;if(trig){if(anti)flutterFloor=detectorEnvelope*1.25f;retriggerRemaining=roundToInt(sr*v("retrigger")*.001);eventPre=latency-jmin(ahead,onsetAge);onsetTracking=false;onsetAge=0;}else if(!mt&&detectorEnvelope<effectiveThreshold*.7079458f)armed=true;if(anti&&!mt&&!armed)flutterFloor=jmax(flutterFloor,detectorEnvelope*1.25f);
 while(it!=midi.cend()&&(*it).samplePosition<=i){if(mt&&(*it).getMessage().isNoteOn()){trig=true;eventPre=latency;}++it;}
 if(trig){samplePending=true;age=0;triggerLamp=roundToInt(sr*.100);}if(triggerLamp>0)--triggerLamp;const int pre=eventPre;if(samplePending&&age>=pre){activeSample=jlimit(0,(int)std::size(transientLibrary)-1,(int)v("transientSample"));samplePos=v("transient")>0?0:1e9;samplePending=false;}bool pending=age<pre;bool hold=!pending&&age<pre+h;float t=jlimit(0.f,1.f,(float)(age-pre-h)/d);double f=pending?end:hold?20000:(log?start*std::pow(end/start,t):start+(end-start)*t);
 // Short coefficient smoothing and wet crossfade suppress switching clicks.
 double alpha=1-std::exp(-1/(sr*.00015));smoothF+=alpha*(f-smoothF);if(hold)mix=0.f;else if(!pending)mix=1.f;
 auto c=Coeff::make(sr,smoothF,g,.70710678);float og=output.getNextValue();int remaining=pre+h+d-age;float gateGain=(!gate)?1.f:(pending||remaining<=0)?0.f:jmin(1.f,(float)remaining/fade);
 for(int ch=0;ch<out.getNumChannels();++ch){delay.setSample(ch,writePos,main.getSample(ch,i));float x=delay.getSample(ch,(writePos+1)%(latency+1)),y=shelf[ch].run(x,c);float click=0;const auto& sample=transientLibrary[activeSample];if(v("transient")>0&&samplePos<sample.frames){int k=(int)samplePos;float frac=(float)(samplePos-k);auto read=[&](int n,int channel){return n<sample.frames?sample.pcm[2*n+channel]:0.f;};auto interp=[&](int channel){return read(k,channel)*(1-frac)+read(k+1,channel)*frac;};click=(out.getNumChannels()==1?.5f*(interp(0)+interp(1)):interp(ch))*Decibels::decibelsToGain(v("transientLevel"))*(v("polarity")>0?-1.f:1.f);}float z=bypass?x:((x+mix*(y-x))*gateGain+click)*og;out.setSample(ch,i,z);pk[ch]=jmax(pk[ch],std::abs(z));}
 if(samplePos<transientLibrary[activeSample].frames)samplePos+=44100.0/sr*std::pow(2.0,v("pitch")/12.0);writePos=(writePos+1)%(latency+1);if(age<latency+h+d+1)++age;live=(float)smoothF;position=pending?1.f:hold?-jlimit(0.f,1.f,(float)(pre+h-age)/jmax(1,h)):t;wet=mix;
 }triggerLit=triggerLamp>0;level=Decibels::gainToDecibels(peak);outL=Decibels::gainToDecibels(pk[0]);outR=Decibels::gainToDecibels(pk[1]);midi.clear();}
 const String getName() const override{return "LM18-TriggerShelf";} bool acceptsMidi() const override{return true;} bool producesMidi() const override{return false;} bool isMidiEffect() const override{return false;} double getTailLengthSeconds() const override{return 0;} int getNumPrograms() override{return 1;} int getCurrentProgram() override{return 0;} void setCurrentProgram(int) override{} const String getProgramName(int) override{return {};} void changeProgramName(int,const String&) override{}
 bool hasEditor() const override{return true;} AudioProcessorEditor* createEditor() override;
 void getStateInformation(MemoryBlock& b) override{auto xml=p.copyState().createXml();copyXmlToBinary(*xml,b);} void setStateInformation(const void* data,int n) override{if(auto xml=getXmlFromBinary(data,n))if(xml->hasTagName(p.state.getType()))p.replaceState(ValueTree::fromXml(*xml));}
};
class Editor final:public AudioProcessorEditor,private Timer {
 Plugin& p; ComboBox sampleChoice; std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> sampleAttachment; OwnedArray<Slider> sliders;OwnedArray<Label> labels;OwnedArray<ToggleButton> buttons;
 std::vector<std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment>> sa;
 std::vector<std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment>> ba;
 Colour green=Colour::fromRGB(111,225,75);
public:
 Editor(Plugin& x):AudioProcessorEditor(x),p(x){
 for(auto id:{"threshold","freq","q","gain","start","end","hold","decay","output","lookahead","transientLevel","pitch","retrigger","recovery"}){auto* s=sliders.add(new Slider(Slider::RotaryHorizontalVerticalDrag,Slider::TextBoxBelow));s->setColour(Slider::rotarySliderFillColourId,green);s->setTextBoxStyle(Slider::TextBoxBelow,false,95,22);addAndMakeVisible(s);sa.push_back(std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(p.p,id,*s));auto* l=labels.add(new Label({},p.p.getParameter(id)->getName(30)));l->setJustificationType(Justification::centred);addAndMakeVisible(l);}
 for(auto id:{"external","midi","filter","log","bypass","gate","transient","polarity","antiflutter"}){auto* b=buttons.add(new ToggleButton(String(id)=="gate"?"GATE":String(id)=="transient"?"TRANSIENT":String(id)=="polarity"?String::fromUTF8("\xc3\x98"):String(id)=="antiflutter"?"ANTI-FLUTTER":String(id)));addAndMakeVisible(b);ba.push_back(std::make_unique<AudioProcessorValueTreeState::ButtonAttachment>(p.p,id,*b));}
 sampleChoice.addItemList(Plugin::sampleNames(),1);addAndMakeVisible(sampleChoice);sampleAttachment=std::make_unique<AudioProcessorValueTreeState::ComboBoxAttachment>(p.p,"transientSample",sampleChoice);setSize(1100,865);startTimerHz(60);}
 void resized() override {int xs[]={25,10,110,260,420,580,740,900,930,930,740,900,260,420};int ys[]={100,330,330,505,505,505,505,505,130,365,660,660,710,710};for(int i=0;i<14;++i){labels[i]->setBounds(xs[i],ys[i],i==0?180:100,22);sliders[i]->setBounds(xs[i],ys[i]+22,i==0?180:100,105);}buttons[0]->setBounds(15,65,100,25);buttons[1]->setBounds(115,65,90,25);buttons[2]->setBounds(20,295,150,25);buttons[3]->setBounds(800,425,100,25);buttons[4]->setBounds(940,320,120,25);buttons[5]->setBounds(940,345,120,25);buttons[6]->setBounds(260,675,150,30);sampleChoice.setBounds(420,675,230,30);buttons[7]->setBounds(660,675,65,30);buttons[8]->setBounds(540,740,170,30);}
 void timerCallback() override{bool audio=p.v("midi")<=0;for(int i:{0,1,2,9,12,13})sliders[i]->setEnabled(audio);buttons[0]->setEnabled(audio);buttons[2]->setEnabled(audio);buttons[8]->setEnabled(audio);repaint();}
 void paint(Graphics& g) override{
 g.fillAll(Colour(0xff17191c));g.setColour(Colours::white);g.setFont(25);g.drawText("LM18 | TriggerShelf  V0.11",20,10,700,40,Justification::centredLeft);
 auto panel=[&](Rectangle<float> r){g.setColour(Colour(0xff101214));g.fillRoundedRectangle(r,8);g.setColour(Colour(0xff44484b));g.drawRoundedRectangle(r,8,1);};
 Rectangle<float> r(230,65,680,265),e(230,345,680,140),sc(15,445,195,170);panel(r);panel(e);panel(sc);
 auto graph=[&](Rectangle<float> a,Coeff c,Colour col,bool band){Path path;for(int i=0;i<=300;++i){double f=20*std::pow(1000.,i/300.);double db=c.db(p.rate.load(),f);float y=band?a.getBottom()-jlimit(0.,1.,(db+48)/48)*a.getHeight():a.getCentreY()-jlimit(-24.,24.,db)*a.getHeight()/48;float x=a.getX()+a.getWidth()*i/300;if(i==0)path.startNewSubPath(x,y);else path.lineTo(x,y);}g.setColour(col);g.strokePath(path,PathStrokeType(2));};
 g.setColour(Colours::grey);for(int i=0;i<=4;++i){float y=r.getY()+r.getHeight()*i/4;g.drawHorizontalLine((int)y,r.getX(),r.getRight());}double sr=p.rate.load();float gain=p.v("gain");graph(r,Coeff::make(sr,p.v("start"),gain,.7071),Colours::orange,false);graph(r,Coeff::make(sr,p.v("end"),gain,.7071),Colours::grey,false);graph(r,Coeff::make(sr,p.live.load(),gain*p.wet.load(),.7071),green,false);graph(sc,Coeff::make(sr,p.v("freq"),0,p.v("q"),true),green,true);
 Path env;float h=p.v("hold")>0?45:0;float st=p.v("start"),en=p.v("end");auto yy=[&](float f){return e.getBottom()-e.getHeight()*f/20000;};env.startNewSubPath(e.getX(),yy(en));env.lineTo(e.getX(),yy(20000));env.lineTo(e.getX()+h,yy(20000));env.lineTo(e.getX()+h,yy(st));for(int i=0;i<=200;++i){float t=i/200.f;float f=p.v("log")>0?st*std::pow(en/st,t):st+(en-st)*t;env.lineTo(e.getX()+h+(e.getWidth()-h)*t,yy(f));}g.setColour(green);g.strokePath(env,PathStrokeType(2));float pos=p.position.load();float px=e.getX()+(pos<0?h*(1+pos):h+(e.getWidth()-h)*pos);g.setColour(Colours::white);g.drawVerticalLine((int)px,e.getY(),e.getBottom());
 auto meter=[&](int x,int y,int w,int ht,float db){g.setColour(Colour(0xff080909));g.fillRect(x,y,w,ht);int n=roundToInt(ht*jlimit(0.f,1.f,(db+60)/60));g.setColour(green);g.fillRect(x,y+ht-n,w,n);};meter(1050,85,12,220,p.outL.load());meter(1066,85,12,220,p.outR.load());g.setColour(Colours::white);g.setFont(13);g.drawText("Detector "+String(p.level.load(),1)+" dBFS",15,250,195,25,Justification::centred);meter(205,105,12,140,p.level.load());float ty=245-140*jlimit(0.f,1.f,(p.v("threshold")+60)/60);g.setColour(Colours::orange);g.drawHorizontalLine(roundToInt(ty),201,221);g.setColour(p.triggerLit.load()?green:Colours::darkgrey);g.fillEllipse(20.f,280.f,10.f,10.f);g.setColour(Colours::white);g.drawText("TRIGGER",35,275,100,20,Justification::centredLeft);g.drawText("HIGH SHELF / ENVELOPE",240,620,600,20,Justification::centredLeft);
 }
};
AudioProcessorEditor* Plugin::createEditor(){return new Editor(*this);}
AudioProcessor* JUCE_CALLTYPE createPluginFilter(){return new Plugin();}
